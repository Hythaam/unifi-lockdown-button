#include "Lockdown.h"

#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <vector>

#include "ButtonInput.h"
#include "Config.h"
#include "Logger.h"
#include "Net.h"
#include "UnifiAccess.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "lockdown";
constexpr const char *kStateNamespace = "lockdownst";
constexpr const char *kPoliciesClearedKey = "pcleared";
constexpr const char *kLegacyEngagedKey = "engaged";  // 1.1.x: doors + policies done
constexpr const char *kDoorSnapshotKey = "doorsnap";
// NVS caps a string value at 4000 bytes including the terminator.
constexpr size_t kDoorSnapshotMaxBytes = 3900;
constexpr uint32_t kDoorCacheRetryMs = 30000;

Preferences g_state;
bool g_stateReady = false;
// Every non-exempt policy has been cleared. Persisted, so a reboot mid-
// lockdown does not clear them twice.
bool g_policiesCleared = false;
// The last door pass left no door open. RAM only: after a reboot a pass runs
// again before the lockdown counts as engaged.
bool g_doorsSecured = false;
String g_lastError;
uint32_t g_attempts = 0;
uint32_t g_nextAttemptMs = 0;
bool g_waiting = false;
uint32_t g_lastSuperviseMs = 0;

bool policySnapshotExists() { return LittleFS.exists(SNAPSHOT_PATH); }

void setPoliciesCleared(bool value) {
  g_policiesCleared = value;
  if (g_stateReady) g_state.putBool(kPoliciesClearedKey, value);
}

uint32_t backoffMs(uint32_t attempts) {
  if (attempts <= 1) return 5000;
  if (attempts == 2) return 10000;
  if (attempts == 3) return 30000;
  return 60000;
}

void fail(const String &why) {
  g_lastError = why;
  g_attempts++;
  g_nextAttemptMs = millis() + backoffMs(g_attempts);
  LOGE(kTag, "%s (attempt %lu, retrying in %lu ms)", why.c_str(),
       static_cast<unsigned long>(g_attempts),
       static_cast<unsigned long>(backoffMs(g_attempts)));
}

void appendError(String &errors, const String &why) {
  if (errors.length()) errors += "; ";
  errors += why;
}

// Same threshold as Logger: true once SNTP has set the wall clock.
bool clockIsSet(uint32_t &now) {
  time_t t = time(nullptr);
  now = static_cast<uint32_t>(t);
  return t > 1700000000;
}

// ---------------------------------------------------------------- doors ----

struct CachedDoor {
  String id;
  String name;
  bool unlocked = false;  // relay state when the list was fetched
};

// Refreshed in the background (see housekeeping) so a press goes straight to
// its first lock call instead of waiting on GET /doors. Only the loop task
// writes it, and never while door workers are running.
std::vector<CachedDoor> g_doorCache;
bool g_doorCacheValid = false;
bool g_doorCacheTried = false;
uint32_t g_doorCacheMs = 0;
uint32_t g_doorCacheAttemptMs = 0;

bool refreshDoorCache(String &why) {
  g_doorCacheTried = true;
  g_doorCacheAttemptMs = millis();
  JsonDocument doc;
  UnifiCallResult r = unifiFetchDoors(doc);
  if (!r.ok) {
    why = String("could not fetch doors: ") + r.message;
    return false;
  }
  std::vector<CachedDoor> fresh;
  uint32_t noHub = 0;
  for (JsonObjectConst door : doc["data"].as<JsonArrayConst>()) {
    // A door without a hub has nothing to drive.
    if (!(door["is_bind_hub"] | false)) {
      noHub++;
      continue;
    }
    CachedDoor d;
    d.id = door["id"] | "";
    d.name = door["name"] | "?";
    d.unlocked = strcmp(door["door_lock_relay_status"] | "", "unlock") == 0;
    if (d.id.length()) fresh.push_back(d);
  }
  if (!g_doorCacheValid || fresh.size() != g_doorCache.size()) {
    LOGI(kTag, "door list: %u hub-bound doors (%lu without a hub ignored)", fresh.size(),
         static_cast<unsigned long>(noHub));
  }
  g_doorCache.swap(fresh);
  g_doorCacheValid = true;
  g_doorCacheMs = millis();
  return true;
}

String doorName(const String &id) {
  for (const CachedDoor &d : g_doorCache) {
    if (d.id == id) return d.name;
  }
  return id;
}

// A door this lockdown has locked, and the state it was in beforehand. The
// list lives in NVS and each entry is written before its door is touched, so a
// reboot mid-lockdown still knows which doors to reopen, and until when.
struct DoorEntry {
  String id;
  String type;         // rule before the first lock: schedule, custom,
                       // keep_unlock, or "unknown" if it could not be read
  uint32_t ended = 0;  // when that state was due to end (Unix s; 0 = unknown)
  bool secured = false;
  bool restored = false;
};

std::vector<DoorEntry> g_doors;
bool g_doorSnapExists = false;
// The first pass of this lockdown has run, so a custom/keep_unlock rule seen
// from now on was set by a person during the lockdown, not before it.
bool g_doorCaptureDone = false;
// Doors whose mid-lockdown rule was left alone, so it is logged only once.
std::vector<String> g_respected;
SemaphoreHandle_t g_doorMutex = nullptr;

// Guards g_doors, g_respected and the NVS writes of the door snapshot, which
// the door workers share.
class DoorLock {
 public:
  DoorLock() {
    if (g_doorMutex) xSemaphoreTake(g_doorMutex, portMAX_DELAY);
  }
  ~DoorLock() {
    if (g_doorMutex) xSemaphoreGive(g_doorMutex);
  }
};

int findDoor(const String &id) {
  for (size_t i = 0; i < g_doors.size(); i++) {
    if (g_doors[i].id == id) return static_cast<int>(i);
  }
  return -1;
}

// Caller holds DoorLock. The RAM copy is authoritative until the next boot, so
// a failed write is logged and the lockdown carries on.
bool persistDoors() {
  g_doorSnapExists = true;
  JsonDocument doc;
  doc["c"] = g_doorCaptureDone;
  JsonArray list = doc["d"].to<JsonArray>();
  for (const DoorEntry &e : g_doors) {
    JsonObject o = list.add<JsonObject>();
    o["i"] = e.id;
    o["t"] = e.type;
    o["e"] = e.ended;
    o["s"] = e.secured;
    o["r"] = e.restored;
  }
  String out;
  serializeJson(doc, out);
  if (out.length() > kDoorSnapshotMaxBytes) {
    LOGE(kTag, "door snapshot is %u bytes, over the NVS limit; a reboot now would lose "
               "which doors to reopen", out.length());
    return false;
  }
  if (!g_stateReady || g_state.putString(kDoorSnapshotKey, out) != out.length()) {
    LOGE(kTag, "could not write the door snapshot to NVS");
    return false;
  }
  return true;
}

void loadDoorSnapshot() {
  g_doors.clear();
  g_doorCaptureDone = false;
  g_doorSnapExists = g_stateReady && g_state.isKey(kDoorSnapshotKey);
  if (!g_doorSnapExists) return;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, g_state.getString(kDoorSnapshotKey, ""));
  if (err) {
    // Fails secure: with nothing to reopen, the doors this lockdown locked stay
    // locked until their next unlock window.
    LOGE(kTag, "door snapshot in NVS is unreadable (%s); locked doors will not be reopened "
               "on release", err.c_str());
    g_doorCaptureDone = true;
    return;
  }
  g_doorCaptureDone = doc["c"] | false;
  for (JsonObjectConst o : doc["d"].as<JsonArrayConst>()) {
    DoorEntry e;
    e.id = o["i"] | "";
    e.type = o["t"] | "";
    e.ended = o["e"].as<uint32_t>();
    e.secured = o["s"] | false;
    e.restored = o["r"] | false;
    if (e.id.length()) g_doors.push_back(e);
  }
}

void deleteDoorSnapshot() {
  DoorLock lock;
  if (g_stateReady) g_state.remove(kDoorSnapshotKey);
  g_doors.clear();
  g_respected.clear();
  g_doorCaptureDone = false;
  g_doorSnapExists = false;
}

// --- worker pool ---

using DoorJobFn = void (*)(size_t index, void *ctx);

struct DoorPool {
  std::atomic<size_t> next{0};
  size_t count = 0;
  DoorJobFn fn = nullptr;
  void *ctx = nullptr;
  SemaphoreHandle_t done = nullptr;
};

void drainPool(DoorPool &pool) {
  for (;;) {
    size_t i = pool.next.fetch_add(1);
    if (i >= pool.count) return;
    pool.fn(i, pool.ctx);
  }
}

void poolWorker(void *arg) {
  DoorPool *pool = static_cast<DoorPool *>(arg);
  drainPool(*pool);
  xSemaphoreGive(pool->done);
  vTaskDelete(nullptr);
}

// Runs fn(0) .. fn(count - 1) on up to UNIFI_DOOR_WORKERS tasks and returns
// once all of them have finished. Lock-rule calls spend 6-7 s waiting on the
// controller, so overlapping them is what brings a lockdown down from minutes.
// Each worker holds one TLS session, so the pool is sized down to free heap;
// if no task can be started the jobs run here instead.
void runDoorJobs(size_t count, DoorJobFn fn, void *ctx) {
  if (count == 0) return;
  size_t freeHeap = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
  size_t byHeap = std::max<size_t>(1, freeHeap / UNIFI_TLS_HEAP_BYTES);
  size_t workers = std::min<size_t>(count, std::min<size_t>(UNIFI_DOOR_WORKERS, byHeap));

  DoorPool pool;
  pool.count = count;
  pool.fn = fn;
  pool.ctx = ctx;
  pool.done = xSemaphoreCreateCounting(workers, 0);
  size_t started = 0;
  if (pool.done) {
    for (size_t w = 0; w < workers; w++) {
      if (xTaskCreate(poolWorker, "doorjob", UNIFI_DOOR_WORKER_STACK, &pool, 1, nullptr) ==
          pdPASS) {
        started++;
      }
    }
  }
  // Heap-limited pools are reported once; a task that would not start, always.
  static bool reportedHeapLimit = false;
  if (started < workers || (byHeap < UNIFI_DOOR_WORKERS && !reportedHeapLimit)) {
    reportedHeapLimit = reportedHeapLimit || started == workers;
    LOGW(kTag, "door jobs on %u of %u workers (free heap %u bytes)", started,
         static_cast<unsigned>(UNIFI_DOOR_WORKERS), freeHeap);
  }
  if (started == 0) drainPool(pool);
  for (size_t w = 0; w < started; w++) xSemaphoreTake(pool.done, portMAX_DELAY);
  if (pool.done) vSemaphoreDelete(pool.done);
}

// --- locking ---

// Rules that leave a door open: an active unlock window, a timed unlock, or a
// standing keep-unlocked.
bool isOpenRule(const String &type) {
  return type == "schedule" || type == "custom" || type == "keep_unlock";
}

// lock_now ends an active unlock window and any temporary unlock (API
// reference §7.10) and leaves badge access to the access policies, which is
// the point: keep_lock and the emergency lockdown both refused exempt badges
// on the live controller. Whether lock_now also ends keep_unlock is
// undocumented, so the rule is read back, and a door still open is reset
// (which drops its rule) and locked again.
bool lockDoor(const CachedDoor &door, String &why) {
  const char *id = door.id.c_str();
  UnifiCallResult r = unifiSetDoorLockRule(id, "lock_now");
  if (!r.ok) {
    why = r.message;
    return false;
  }
  UnifiLockRule after;
  r = unifiGetDoorLockRule(id, after);
  if (!r.ok) {
    why = String("lock_now sent but not confirmed: ") + r.message;
    return false;
  }
  if (!isOpenRule(after.type)) return true;

  LOGW(kTag, "%s still %s after lock_now; resetting it and locking again", door.name.c_str(),
       after.type.c_str());
  r = unifiSetDoorLockRule(id, "reset");
  if (r.ok) r = unifiSetDoorLockRule(id, "lock_now");
  if (r.ok) r = unifiGetDoorLockRule(id, after);
  if (!r.ok) {
    why = r.message;
    return false;
  }
  if (isOpenRule(after.type)) {
    why = String("still ") + after.type + " after reset + lock_now";
    return false;
  }
  return true;
}

struct DoorPass {
  const std::vector<CachedDoor> *doors = nullptr;
  bool initial = false;  // rules seen now are the pre-lockdown state
  std::atomic<uint32_t> locked{0};
  std::atomic<uint32_t> failed{0};
  String firstError;  // guarded by DoorLock
};

void noteDoorFailure(DoorPass &pass, const CachedDoor &door, const String &why) {
  pass.failed++;
  LOGE(kTag, "could not lock %s: %s", door.name.c_str(), why.c_str());
  DoorLock lock;
  if (!pass.firstError.length()) pass.firstError = door.name + ": " + why;
}

void secureDoorJob(size_t index, void *arg) {
  DoorPass &pass = *static_cast<DoorPass *>(arg);
  const CachedDoor &door = (*pass.doors)[index];
  UnifiLockRule rule;
  UnifiCallResult got = unifiGetDoorLockRule(door.id.c_str(), rule);

  // A door can be inside its unlock window and still locked: a "first person
  // in" schedule waits for a designated badge (seen live on Green Room and
  // Stairs: rule "schedule", relay locked). Only a door whose relay is
  // actually released counts as open, so the lift never unlocks a door the
  // schedule was still holding shut. If the relay cannot be read the door is
  // locked anyway, with nothing recorded to reopen.
  bool relayKnown = true;
  bool relayUnlocked = true;
  if (got.ok && rule.type == "schedule") {
    relayKnown = unifiGetDoorRelayUnlocked(door.id.c_str(), relayUnlocked).ok;
  }
  bool heldShut = rule.type == "schedule" && relayKnown && !relayUnlocked;

  bool act = false;
  {
    DoorLock lock;
    int at = findDoor(door.id);
    bool changed = false;
    if (!got.ok && got.httpCode != 404) {
      // State unknown. On the first pass it is locked anyway - an unreadable
      // door must not be the one left open - with nothing recorded to reopen.
      if (pass.initial && at < 0) {
        g_doors.push_back(DoorEntry{door.id, "unknown"});
        act = changed = true;
      } else if (at >= 0 && !g_doors[at].secured) {
        act = true;
      }
    } else if (got.httpCode == 404) {
      // Deleted from the controller since it was listed; nothing to lock.
      if (at >= 0 && !g_doors[at].secured) g_doors[at].secured = changed = true;
    } else if (at >= 0 && !g_doors[at].secured) {
      // Owed from an earlier pass; done once it is no longer open.
      DoorEntry &e = g_doors[at];
      act = isOpenRule(rule.type) && !heldShut;
      if (!act) {
        e.secured = changed = true;
      } else if (rule.type == "schedule" && e.type != "keep_unlock" && relayKnown) {
        e.ended = std::max(e.ended, rule.endedTime);
        changed = true;
      }
    } else if (heldShut) {
      // In its window but still locked: nothing to end, nothing to reopen.
    } else if (rule.type == "schedule") {
      // In an unlock window: open at the press, or a window that opened since.
      // The latest window end is what the lift reopens the door until.
      // ASSUMES ended_time on a "schedule" rule is the end of that window.
      // An unreadable relay records no end time, so the door is not reopened.
      uint32_t ended = relayKnown ? rule.endedTime : 0;
      if (at < 0) {
        g_doors.push_back(DoorEntry{door.id, relayKnown ? "schedule" : "unknown", ended});
      } else {
        DoorEntry &e = g_doors[at];
        if (e.type == "unknown" && relayKnown) e.type = "schedule";
        if (e.type != "keep_unlock") e.ended = std::max(e.ended, ended);
        e.secured = false;
      }
      act = changed = true;
    } else if (pass.initial && at < 0 && (rule.type == "custom" || rule.type == "keep_unlock")) {
      g_doors.push_back(DoorEntry{door.id, rule.type, rule.endedTime});
      act = changed = true;
    } else if (rule.type == "custom" || rule.type == "keep_unlock") {
      // Set by a person since the lockdown began - an admin letting responders
      // in, say. Not fought, and logged once.
      if (std::find(g_respected.begin(), g_respected.end(), door.id) == g_respected.end()) {
        g_respected.push_back(door.id);
        LOGW(kTag, "%s was set to %s during the lockdown; leaving it", door.name.c_str(),
             rule.type.c_str());
      }
    }
    // Written before the door is touched, so a reboot mid-call still knows.
    if (changed) persistDoors();
  }
  if (!act) {
    if (!got.ok && got.httpCode != 404) noteDoorFailure(pass, door, got.message);
    return;
  }

  String why;
  if (!lockDoor(door, why)) {
    noteDoorFailure(pass, door, why);
    return;
  }
  {
    DoorLock lock;
    int at = findDoor(door.id);
    if (at >= 0) {
      g_doors[at].secured = true;
      persistDoors();
    }
  }
  pass.locked++;
  LOGI(kTag, "locked %s (was %s)", door.name.c_str(),
       got.ok ? rule.type.c_str() : "unreadable");
}

// Reads every hub-bound door's rule and locks the open ones, doors that were
// unlocked when the list was fetched first. True when no door was left open
// and every door could be read.
bool runDoorPass(bool initial, String &errors) {
  if (!g_doorCacheValid) {
    String why;
    if (!refreshDoorCache(why)) {
      appendError(errors, why);
      return false;
    }
  }
  std::vector<CachedDoor> order(g_doorCache);
  std::stable_partition(order.begin(), order.end(),
                        [](const CachedDoor &d) { return d.unlocked; });

  DoorPass pass;
  pass.doors = &order;
  pass.initial = initial;
  uint32_t startedMs = millis();
  runDoorJobs(order.size(), secureDoorJob, &pass);

  if (initial) {
    DoorLock lock;
    g_doorCaptureDone = true;
    persistDoors();
  }
  if (pass.locked || pass.failed) {
    LOGI(kTag, "door pass: %lu locked, %lu failed, %u checked in %lu ms",
         static_cast<unsigned long>(pass.locked.load()),
         static_cast<unsigned long>(pass.failed.load()), order.size(),
         static_cast<unsigned long>(millis() - startedMs));
  }
  if (pass.failed) {
    appendError(errors, String(static_cast<unsigned long>(pass.failed.load())) +
                            " door(s) not locked, first: " + pass.firstError);
    return false;
  }
  return true;
}

// --- restoring ---

struct RestorePass {
  std::vector<DoorEntry> entries;  // copies of the entries still to restore
  bool clockSet = false;
  uint32_t now = 0;
  std::atomic<uint32_t> reopened{0};
  std::atomic<uint32_t> failed{0};
  String firstError;  // guarded by DoorLock
};

void markRestored(const String &id) {
  DoorLock lock;
  int at = findDoor(id);
  if (at >= 0) {
    g_doors[at].restored = true;
    persistDoors();
  }
}

// Puts a door back the way it would be had the lockdown not happened. Unlock
// schedules are never modified (the API cannot read or write them), so a door
// whose window is still running is reopened with a timed unlock for the rest
// of that window, and later windows run as configured.
void restoreDoorJob(size_t index, void *arg) {
  RestorePass &pass = *static_cast<RestorePass *>(arg);
  const DoorEntry &e = pass.entries[index];
  String name = doorName(e.id);
  const char *id = e.id.c_str();

  UnifiLockRule now;
  UnifiCallResult r = unifiGetDoorLockRule(id, now);
  String outcome;
  if (!r.ok && r.httpCode == 404) {
    LOGW(kTag, "%s is no longer on the controller; dropping it from the door snapshot",
         name.c_str());
    markRestored(e.id);
    return;
  }
  if (r.ok) {
    if (now.type == "keep_lock" || now.type == "custom" ||
        (now.type == "keep_unlock" && e.type != "keep_unlock")) {
      // Someone set this during the lockdown; their rule stands.
      outcome = String("left as set during the lockdown (") + now.type + ")";
    } else if (e.type == "keep_unlock") {
      if (now.type != "keep_unlock") r = unifiSetDoorLockRule(id, "keep_unlock");
      outcome = "keep_unlock put back";
    } else if (now.type == "schedule") {
      outcome = "already open on its schedule";
    } else if ((e.type == "schedule" || e.type == "custom") && e.ended) {
      if (!pass.clockSet) {
        outcome = "left locked: the device clock is not set, so the time left is unknown";
      } else if (e.ended > pass.now + 60) {
        // Rounded down: the door locks up to a minute early rather than late.
        uint32_t minutes = (e.ended - pass.now) / 60;
        if (minutes > UNIFI_REOPEN_MAX_MIN) {
          // Not a plausible window end - keep_* rules report decades ahead, for
          // instance. Leaving the door locked is the safe way to be wrong.
          outcome = String("left locked: recorded window end is ") + minutes / 60 +
                    " h away, which does not look like an unlock window";
        } else {
          r = unifiSetDoorLockRule(id, "custom", minutes);
          if (!r.ok && minutes > UNIFI_CUSTOM_UNLOCK_FALLBACK_MIN) {
            LOGW(kTag, "%s: custom unlock for %lu min refused (%s); trying %d min", name.c_str(),
                 static_cast<unsigned long>(minutes), r.message.c_str(),
                 UNIFI_CUSTOM_UNLOCK_FALLBACK_MIN);
            minutes = UNIFI_CUSTOM_UNLOCK_FALLBACK_MIN;
            r = unifiSetDoorLockRule(id, "custom", minutes);
          }
          if (r.ok) {
            pass.reopened++;
            outcome = String("reopened for ") + minutes + " min, to the end of its window";
            // The reference documents no maximum interval, so check what the
            // controller actually stored.
            UnifiLockRule check;
            if (unifiGetDoorLockRule(id, check).ok && check.type == "custom" &&
                check.endedTime + 120 < e.ended) {
              LOGW(kTag, "%s will lock %lu min before its window would have ended", name.c_str(),
                   static_cast<unsigned long>((e.ended - check.endedTime) / 60));
            }
          }
        }
      } else {
        outcome = "left locked: its window ended during the lockdown";
      }
    } else {
      outcome = "left locked: nothing recorded to reopen";
    }
  }
  if (!r.ok) {
    pass.failed++;
    LOGE(kTag, "could not restore %s: %s", name.c_str(), r.message.c_str());
    DoorLock lock;
    if (!pass.firstError.length()) pass.firstError = name + ": " + r.message;
    return;
  }
  LOGI(kTag, "%s: %s", name.c_str(), outcome.c_str());
  markRestored(e.id);
}

bool restoreDoors(String &errors, uint32_t &reopened) {
  RestorePass pass;
  {
    DoorLock lock;
    for (const DoorEntry &e : g_doors) {
      if (!e.restored) pass.entries.push_back(e);
    }
  }
  pass.clockSet = clockIsSet(pass.now);
  runDoorJobs(pass.entries.size(), restoreDoorJob, &pass);
  reopened = pass.reopened;
  if (pass.failed) {
    appendError(errors, String(static_cast<unsigned long>(pass.failed.load())) +
                            " door(s) not restored, first: " + pass.firstError);
    return false;
  }
  deleteDoorSnapshot();
  return true;
}

// A lockdown engaged by 1.1.x firmware left every door on keep_lock and wrote
// no door snapshot; this undoes it the way 1.1.x would have.
struct LegacyPass {
  const std::vector<CachedDoor> *doors = nullptr;
  std::atomic<uint32_t> failed{0};
  String firstError;  // guarded by DoorLock
};

void legacyResetJob(size_t index, void *arg) {
  LegacyPass &pass = *static_cast<LegacyPass *>(arg);
  const CachedDoor &door = (*pass.doors)[index];
  UnifiLockRule rule;
  UnifiCallResult r = unifiGetDoorLockRule(door.id.c_str(), rule);
  if (r.ok && rule.type == "keep_lock") r = unifiSetDoorLockRule(door.id.c_str(), "reset");
  if (r.ok) return;
  pass.failed++;
  LOGE(kTag, "could not reset %s: %s", door.name.c_str(), r.message.c_str());
  DoorLock lock;
  if (!pass.firstError.length()) pass.firstError = door.name + ": " + r.message;
}

bool legacyResetDoors(String &errors) {
  if (!g_doorCacheValid) {
    String why;
    if (!refreshDoorCache(why)) {
      appendError(errors, why);
      return false;
    }
  }
  LegacyPass pass;
  pass.doors = &g_doorCache;
  runDoorJobs(g_doorCache.size(), legacyResetJob, &pass);
  if (pass.failed) {
    appendError(errors, String("could not reset keep_lock left by 1.1.x firmware: ") +
                            pass.firstError);
    return false;
  }
  return true;
}

// ------------------------------------------------------------- policies ----

bool writeSnapshot(JsonDocument &policies) {
  JsonDocument out;
  out["saved_at_epoch"] = static_cast<uint32_t>(time(nullptr));
  out["saved_at_boot"] = logBootId();
  out["exempt_policy_ids"] = configGet(PARAM_LOCKDOWN_EXEMPT_POLICY_IDS);
  out["policies"] = policies["data"];

  File f = LittleFS.open(SNAPSHOT_TMP_PATH, "w", true);
  if (!f) {
    LOGE(kTag, "could not open %s for writing", SNAPSHOT_TMP_PATH);
    return false;
  }
  size_t written = serializeJson(out, f);
  f.close();
  if (written == 0) {
    LOGE(kTag, "snapshot serialisation produced no output");
    LittleFS.remove(SNAPSHOT_TMP_PATH);
    return false;
  }

  if (LittleFS.exists(SNAPSHOT_PATH)) LittleFS.remove(SNAPSHOT_PATH);
  if (!LittleFS.rename(SNAPSHOT_TMP_PATH, SNAPSHOT_PATH)) {
    LOGE(kTag, "could not move snapshot into place");
    return false;
  }
  LOGI(kTag, "snapshot of %u policies written to %s (%u bytes)",
       out["policies"].as<JsonArrayConst>().size(), SNAPSHOT_PATH, written);
  return true;
}

bool readSnapshot(JsonDocument &doc) {
  File f = LittleFS.open(SNAPSHOT_PATH, "r");
  if (!f) return false;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    LOGE(kTag, "snapshot at %s is unreadable: %s", SNAPSHOT_PATH, err.c_str());
    return false;
  }
  return doc["policies"].is<JsonArray>();
}

// Walks a comma-separated list, trimming each entry. False once exhausted.
bool nextCsvId(const String &csv, int &cursor, String &out) {
  if (cursor > static_cast<int>(csv.length())) return false;
  int comma = csv.indexOf(',', cursor);
  out = comma < 0 ? csv.substring(cursor) : csv.substring(cursor, comma);
  out.trim();
  cursor = comma < 0 ? static_cast<int>(csv.length()) + 1 : comma + 1;
  return true;
}

bool idInList(const String &csv, const char *id) {
  if (!id || !*id) return false;
  int cursor = 0;
  String item;
  while (nextCsvId(csv, cursor, item)) {
    if (item.length() && item == id) return true;
  }
  return false;
}

// Confirms every configured exempt policy is actually present before we clear
// anything. Without this check a typo in lockdown_exempt_policy_ids would strip
// a policy that was meant to survive - the security team's, say - and leave
// nobody able to open a door. A list that parses to no ids at all is rejected
// for the same reason.
bool exemptListUsable(JsonArrayConst policies, const String &csv, String &why) {
  int cursor = 0;
  String item;
  uint32_t seen = 0;
  while (nextCsvId(csv, cursor, item)) {
    if (!item.length()) continue;
    seen++;
    bool found = false;
    for (JsonObjectConst policy : policies) {
      if (item == (policy["id"] | "")) {
        found = true;
        break;
      }
    }
    if (!found) {
      why = String("exempt policy id '") + item + "' was not found on the controller";
      return false;
    }
  }
  if (!seen) {
    why = "lockdown_exempt_policy_ids contains no policy ids";
    return false;
  }
  return true;
}

// A policy's door bindings as sorted "type:id" strings, so two binding lists
// compare equal regardless of order.
std::vector<String> bindingKeys(JsonArrayConst resources) {
  std::vector<String> keys;
  for (JsonObjectConst r : resources) {
    keys.push_back(String(r["type"] | "") + ":" + (r["id"] | ""));
  }
  std::sort(keys.begin(), keys.end());
  return keys;
}

// Fetches the policies and runs the exempt-list safety check on them.
bool fetchCheckedPolicies(JsonDocument &fetched, String &errors) {
  UnifiCallResult fetchResult = unifiFetchPolicies(fetched);
  if (!fetchResult.ok) {
    appendError(errors, String("could not fetch access policies: ") + fetchResult.message);
    return false;
  }
  String why;
  if (!exemptListUsable(fetched["data"].as<JsonArrayConst>(),
                        configGet(PARAM_LOCKDOWN_EXEMPT_POLICY_IDS), why)) {
    appendError(errors, why);
    return false;
  }
  return true;
}

// `prefetched` is a policy list that already passed fetchCheckedPolicies.
bool clearPolicies(String &errors, uint32_t &cleared, uint32_t &skipped,
                   JsonDocument *prefetched) {
  String exemptIds = configGet(PARAM_LOCKDOWN_EXEMPT_POLICY_IDS);

  if (!policySnapshotExists()) {
    JsonDocument own;
    JsonDocument *fetchedPtr = prefetched;
    if (!fetchedPtr) {
      if (!fetchCheckedPolicies(own, errors)) {
        appendError(errors, "refusing to clear any policy");
        return false;
      }
      fetchedPtr = &own;
    }
    JsonDocument &fetched = *fetchedPtr;
    if (!writeSnapshot(fetched)) {
      appendError(errors, "could not persist the policy snapshot; refusing to clear any policy");
      return false;
    }
  } else {
    LOGW(kTag, "reusing the existing policy snapshot; a previous engage did not finish");
  }

  JsonDocument snapshot;
  if (!readSnapshot(snapshot)) {
    appendError(errors, "policy snapshot could not be read back");
    return false;
  }

  for (JsonObjectConst policy : snapshot["policies"].as<JsonArrayConst>()) {
    const char *id = policy["id"] | "";
    if (idInList(exemptIds, id)) {
      skipped++;
      continue;
    }
    JsonDocument empty;
    empty.to<JsonArray>();
    UnifiCallResult putResult = unifiPutPolicyResources(policy, empty.as<JsonArrayConst>());
    if (!putResult.ok) {
      appendError(errors, String("could not clear policy ") + id + ": " + putResult.message);
      return false;
    }
    cleared++;
  }
  setPoliciesCleared(true);
  return true;
}

bool restorePolicies(String &errors, uint32_t &restored) {
  if (!policySnapshotExists()) {
    setPoliciesCleared(false);
    return true;
  }

  JsonDocument snapshot;
  if (!readSnapshot(snapshot)) {
    appendError(errors, "policy snapshot could not be read; NOT deleting it, policies must be "
                        "restored by hand");
    return false;
  }

  // Prefer the list recorded when the snapshot was taken; if the config was
  // changed since, the policies skipped then are still the ones to skip now.
  const char *snapExempt = snapshot["exempt_policy_ids"] | "";
  // A snapshot left on flash by pre-exempt-list firmware names one policy.
  if (!*snapExempt) snapExempt = snapshot["lockdown_policy_id"] | "";
  String exemptIds = strlen(snapExempt) ? String(snapExempt)
                                        : configGet(PARAM_LOCKDOWN_EXEMPT_POLICY_IDS);
  for (JsonObjectConst policy : snapshot["policies"].as<JsonArrayConst>()) {
    const char *id = policy["id"] | "";
    if (idInList(exemptIds, id)) continue;
    JsonArrayConst resources = policy["resources"].as<JsonArrayConst>();
    UnifiCallResult putResult = unifiPutPolicyResources(policy, resources);
    if (!putResult.ok) {
      appendError(errors, String("could not restore policy ") + id + ": " + putResult.message);
      return false;
    }
    restored++;
  }

  // Read back before the snapshot goes: the controller has acknowledged a
  // policy write with SUCCESS while storing no doors at all (2026-09). Kept
  // snapshot = the restore is retried with backoff.
  JsonDocument live;
  UnifiCallResult readBack = unifiFetchPolicies(live);
  if (!readBack.ok) {
    appendError(errors, String("restored policies could not be read back (") + readBack.message +
                            "); keeping the snapshot");
    return false;
  }
  uint32_t mismatched = 0;
  String firstMismatch;
  for (JsonObjectConst policy : snapshot["policies"].as<JsonArrayConst>()) {
    const char *id = policy["id"] | "";
    if (idInList(exemptIds, id)) continue;
    JsonArrayConst now;
    bool found = false;
    for (JsonObjectConst candidate : live["data"].as<JsonArrayConst>()) {
      if (strcmp(candidate["id"] | "", id) == 0) {
        now = candidate["resources"].as<JsonArrayConst>();
        found = true;
        break;
      }
    }
    if (!found || bindingKeys(now) != bindingKeys(policy["resources"].as<JsonArrayConst>())) {
      if (!mismatched) firstMismatch = policy["name"] | id;
      mismatched++;
    }
  }
  if (mismatched) {
    appendError(errors, String(static_cast<unsigned long>(mismatched)) +
                            " restored policies read back different from the snapshot, first: " +
                            firstMismatch + "; keeping the snapshot");
    return false;
  }

  LittleFS.remove(SNAPSHOT_PATH);
  setPoliciesCleared(false);
  LOGI(kTag, "restored policies read back identical to the snapshot");
  return true;
}

// ---------------------------------------------------------- transitions ----

// The exempt-list safety check gates everything: if a configured exempt
// policy is missing from the controller, nothing is changed at all. Then doors,
// since a door on an unlock schedule ignores badge policies and until it is
// locked the lockdown does nothing there. Then policies, so only the exempt
// ones open the now-locked doors. Past the check, a failure on either side
// does not stop the other; the whole thing is retried with backoff.
bool engage() {
  String errors;
  JsonDocument checked;
  bool haveChecked = false;
  if (!policySnapshotExists() && !g_policiesCleared) {
    if (!fetchCheckedPolicies(checked, errors)) {
      fail(errors + "; refusing to lock any door or clear any policy");
      return false;
    }
    haveChecked = true;
  }

  bool initial = !g_doorCaptureDone;
  if (!g_doorSnapExists) {
    // Created before the first call, so from here on a reboot knows doors may
    // have been locked.
    DoorLock lock;
    g_doors.clear();
    g_respected.clear();
    persistDoors();
  }
  g_doorsSecured = runDoorPass(initial, errors);
  g_lastSuperviseMs = millis();

  uint32_t cleared = 0;
  uint32_t skipped = 0;
  bool alreadyCleared = g_policiesCleared;
  bool policiesOk =
      alreadyCleared || clearPolicies(errors, cleared, skipped, haveChecked ? &checked : nullptr);

  if (!g_doorsSecured || !policiesOk) {
    fail(errors);
    return false;
  }
  size_t held;
  {
    DoorLock lock;
    held = g_doors.size();
  }
  if (alreadyCleared) {
    LOGI(kTag, "LOCKDOWN ENGAGED - every door now locked (%u held by the lockdown)", held);
  } else {
    LOGI(kTag, "LOCKDOWN ENGAGED - %u open doors locked (badges still governed by policy), "
               "cleared door/door-group resources on %lu policies, left %lu exempt policies "
               "untouched",
         held, static_cast<unsigned long>(cleared), static_cast<unsigned long>(skipped));
  }
  return true;
}

bool restore() {
  String errors;
  if (!g_doorCacheValid) {
    String why;
    refreshDoorCache(why);  // door names for the log; not needed to restore
  }

  bool legacy = policySnapshotExists() && !g_doorSnapExists;
  if (legacy) {
    LOGW(kTag, "policy snapshot without a door snapshot: lockdown engaged by 1.1.x firmware; "
               "resetting its keep_lock doors");
    // Before the policy snapshot, the only sign of a 1.1.x lockdown, is removed.
    if (!legacyResetDoors(errors)) {
      fail(errors);
      return false;
    }
  }

  uint32_t restoredPolicies = 0;
  uint32_t reopened = 0;
  bool ok = restorePolicies(errors, restoredPolicies);
  if (g_doorSnapExists && !restoreDoors(errors, reopened)) ok = false;
  if (!ok) {
    fail(errors);
    return false;
  }
  LOGI(kTag, "LOCKDOWN LIFTED - restored resources on %lu policies, reopened %lu doors whose "
             "windows were still running, snapshots removed",
       static_cast<unsigned long>(restoredPolicies), static_cast<unsigned long>(reopened));
  return true;
}

// Runs only while settled. Keeps the door list fresh, and while a lockdown
// holds re-checks every door, so a schedule window that opens mid-lockdown is
// ended again.
void housekeeping(bool engaged) {
  uint32_t now = millis();
  bool cacheDue = g_doorCacheValid ? now - g_doorCacheMs >= DOOR_CACHE_REFRESH_MS
                                   : !g_doorCacheTried || now - g_doorCacheAttemptMs >= kDoorCacheRetryMs;
  if (cacheDue) {
    String why;
    if (!refreshDoorCache(why)) LOGW(kTag, "%s", why.c_str());
  }

  if (engaged && now - g_lastSuperviseMs >= LOCKDOWN_SUPERVISE_MS) {
    g_lastSuperviseMs = now;
    String errors;
    if (!runDoorPass(false, errors)) {
      // Not settled any more, so the next tick retries the engage with backoff.
      g_doorsSecured = false;
      LOGW(kTag, "lockdown re-check found doors it could not lock: %s", errors.c_str());
    }
  }
}

}  // namespace

void lockdownBegin() {
  g_doorMutex = xSemaphoreCreateMutex();
  g_stateReady = g_state.begin(kStateNamespace, false);
  if (!g_stateReady) {
    LOGE(kTag, "could not open NVS namespace '%s'", kStateNamespace);
  } else {
    g_policiesCleared = g_state.getBool(kPoliciesClearedKey, false);
    if (g_state.isKey(kLegacyEngagedKey)) {
      // 1.1.x kept "doors and policies done" under one flag.
      g_policiesCleared = g_policiesCleared || g_state.getBool(kLegacyEngagedKey, false);
      g_state.remove(kLegacyEngagedKey);
      g_state.putBool(kPoliciesClearedKey, g_policiesCleared);
    }
  }
  loadDoorSnapshot();

  bool policySnap = policySnapshotExists();
  if (policySnap || g_doorSnapExists) {
    LOGW(kTag, "booted mid-lockdown (policy snapshot %s, door snapshot %s with %u doors); the "
               "button state decides whether it is re-applied or lifted",
         policySnap ? "present" : "absent", g_doorSnapExists ? "present" : "absent",
         g_doors.size());
  } else {
    LOGI(kTag, "booted with no snapshot; controller policies and doors are untouched");
  }
}

void lockdownTick() {
  // No decision of either kind before the button has settled: acting on the
  // unsettled boot reading could engage a phantom lockdown, or, with a snapshot
  // on flash and the button genuinely still held, restore one that should stand.
  if (!buttonStateKnown()) return;
  bool desired = buttonEngaged();
  // Lockdown wanted: settled once doors are locked and policies cleared.
  // Normal wanted: settled once no snapshot of either kind remains, so a
  // PARTIAL engage is still rolled back on release.
  bool policySnap = policySnapshotExists();
  bool engaged = policySnap && g_doorSnapExists && g_policiesCleared && g_doorsSecured;
  bool settled = desired ? engaged : (!policySnap && !g_doorSnapExists);
  if (settled) {
    if (g_attempts) {
      g_attempts = 0;
      g_lastError = "";
    }
    g_waiting = false;
    if (configIsComplete() && netIsUp()) housekeeping(desired);
    return;
  }

  if (!configIsComplete()) {
    if (!g_waiting) {
      LOGW(kTag, "button wants %s but configuration is incomplete (missing: %s)",
           desired ? "LOCKDOWN" : "RESTORE", configMissingSummary().c_str());
      g_waiting = true;
    }
    return;
  }
  if (!netIsUp()) {
    if (!g_waiting) {
      LOGW(kTag, "button wants %s but the ethernet link is %s", desired ? "LOCKDOWN" : "RESTORE",
           netStatusLine().c_str());
      g_waiting = true;
    }
    return;
  }
  g_waiting = false;

  if (g_attempts && millis() < g_nextAttemptMs) return;

  LOGI(kTag, "applying %s", desired ? "LOCKDOWN" : "RESTORE");
  bool ok = desired ? engage() : restore();
  if (ok) {
    g_attempts = 0;
    g_lastError = "";
  }
}

bool lockdownIsExempt(const char *policyId) {
  return idInList(configGet(PARAM_LOCKDOWN_EXEMPT_POLICY_IDS), policyId);
}

LockdownState lockdownCurrentState() {
  if (g_waiting) return LOCKDOWN_WAITING;
  bool policySnap = policySnapshotExists();
  if (!policySnap && !g_doorSnapExists) return LOCKDOWN_NORMAL;
  if (policySnap && g_doorSnapExists && g_policiesCleared && g_doorsSecured) {
    return LOCKDOWN_ENGAGED;
  }
  return LOCKDOWN_PARTIAL;
}

const char *lockdownStateName() {
  switch (lockdownCurrentState()) {
    case LOCKDOWN_ENGAGED: return "ENGAGED";
    case LOCKDOWN_PARTIAL: return "PARTIAL (transition incomplete, retrying)";
    case LOCKDOWN_WAITING: return "WAITING (config or link missing)";
    default: return "NORMAL";
  }
}

String lockdownDoorSummary() {
  DoorLock lock;
  if (!g_doorSnapExists) return String();
  uint32_t held = 0;
  uint32_t pending = 0;
  uint32_t restored = 0;
  for (const DoorEntry &e : g_doors) {
    if (e.restored) {
      restored++;
    } else if (e.secured) {
      held++;
    } else {
      pending++;
    }
  }
  String out = String(static_cast<unsigned long>(held)) + " held locked by the lockdown";
  if (pending) out += String(", ") + static_cast<unsigned long>(pending) + " still to lock";
  if (restored) out += String(", ") + static_cast<unsigned long>(restored) + " restored";
  return out;
}

String lockdownLastError() { return g_lastError; }

uint32_t lockdownFailedAttempts() { return g_attempts; }
