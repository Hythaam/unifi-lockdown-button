#include "Lockdown.h"

#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <time.h>

#include "ButtonInput.h"
#include "Config.h"
#include "Logger.h"
#include "Net.h"
#include "UnifiAccess.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "lockdown";
constexpr const char *kStateNamespace = "lockdownst";
constexpr const char *kFullyEngagedKey = "engaged";

Preferences g_state;
bool g_stateReady = false;
bool g_fullyEngaged = false;
String g_lastError;
uint32_t g_attempts = 0;
uint32_t g_nextAttemptMs = 0;
bool g_waiting = false;

bool snapshotExists() { return LittleFS.exists(SNAPSHOT_PATH); }

void setFullyEngaged(bool value) {
  g_fullyEngaged = value;
  if (g_stateReady) g_state.putBool(kFullyEngagedKey, value);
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

// Applies a lock rule to every hub-bound door. "keep_lock" holds doors locked
// over their unlock schedules (valid badges still work, so exempt policies
// keep their access); "reset" returns doors to their configured schedules.
// Doors without a hub cannot be driven and are skipped.
bool applyDoorLockRule(const char *ruleType, const char *verb) {
  JsonDocument doors;
  UnifiCallResult fetchResult = unifiFetchDoors(doors);
  if (!fetchResult.ok) {
    fail(String("could not fetch doors to ") + verb + ": " + fetchResult.message);
    return false;
  }

  uint32_t applied = 0;
  uint32_t skipped = 0;
  for (JsonObjectConst door : doors["data"].as<JsonArrayConst>()) {
    if (!(door["is_bind_hub"] | false)) {
      skipped++;
      continue;
    }
    const char *id = door["id"] | "";
    UnifiCallResult putResult = unifiSetDoorLockRule(id, ruleType);
    if (!putResult.ok) {
      fail(String("could not ") + verb + " door " + id + " (" + (door["name"] | "?") +
           "): " + putResult.message);
      return false;
    }
    applied++;
  }
  LOGI(kTag, "%s %lu doors (%lu without a hub skipped)", verb,
       static_cast<unsigned long>(applied), static_cast<unsigned long>(skipped));
  return true;
}

bool engage() {
  String exemptIds = configGet(PARAM_LOCKDOWN_EXEMPT_POLICY_IDS);

  if (!snapshotExists()) {
    JsonDocument fetched;
    UnifiCallResult fetchResult = unifiFetchPolicies(fetched);
    if (!fetchResult.ok) {
      fail(String("could not fetch access policies: ") + fetchResult.message);
      return false;
    }

    JsonArrayConst policies = fetched["data"].as<JsonArrayConst>();
    String why;
    if (!exemptListUsable(policies, exemptIds, why)) {
      fail(why + "; refusing to clear any policy");
      return false;
    }
    if (!writeSnapshot(fetched)) {
      fail("could not persist the policy snapshot; refusing to clear any policy");
      return false;
    }
  } else {
    LOGW(kTag, "reusing the existing snapshot; a previous engage did not finish");
  }

  JsonDocument snapshot;
  if (!readSnapshot(snapshot)) {
    fail("snapshot could not be read back");
    return false;
  }

  // Doors are force-locked before policies are cleared so the physical
  // lockdown lands first: a door on an unlock schedule ignores badge policies
  // entirely and would otherwise stay open. keep_lock still honours valid
  // badges, so exempt policy holders retain access throughout.
  //
  // NOT YET VALIDATED ON HARDWARE: the API reference (7.10) documents
  // lock_early / lock_now specifically for terminating an *active* unlock
  // schedule, and only describes keep_lock as setting the "keep locked"
  // state. It is unconfirmed whether keep_lock alone immediately locks a door
  // that is mid-unlock-schedule (the Kids West case). Test against a
  // scheduled-open door before trusting this; if keep_lock does not lock it
  // immediately, issue lock_now first, then keep_lock to hold it.
  if (!applyDoorLockRule("keep_lock", "force-lock")) return false;

  uint32_t cleared = 0;
  uint32_t skipped = 0;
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
      setFullyEngaged(false);
      fail(String("could not clear policy ") + id + ": " + putResult.message);
      return false;
    }
    cleared++;
  }

  setFullyEngaged(true);
  LOGI(kTag, "LOCKDOWN ENGAGED - doors force-locked over their schedules, cleared "
             "door/door-group resources on %lu policies, left %lu exempt policies untouched",
       static_cast<unsigned long>(cleared), static_cast<unsigned long>(skipped));
  return true;
}

bool restore() {
  if (!snapshotExists()) {
    LOGI(kTag, "nothing to restore; no snapshot on flash");
    setFullyEngaged(false);
    return true;
  }

  JsonDocument snapshot;
  if (!readSnapshot(snapshot)) {
    fail("snapshot could not be read; NOT deleting it, policies must be restored by hand");
    return false;
  }

  // Prefer the list recorded when the snapshot was taken; if the config was
  // changed since, the policies skipped then are still the ones to skip now.
  const char *snapExempt = snapshot["exempt_policy_ids"] | "";
  // A snapshot left on flash by pre-exempt-list firmware names one policy.
  if (!*snapExempt) snapExempt = snapshot["lockdown_policy_id"] | "";
  String exemptIds = strlen(snapExempt) ? String(snapExempt)
                                        : configGet(PARAM_LOCKDOWN_EXEMPT_POLICY_IDS);
  uint32_t restored = 0;
  for (JsonObjectConst policy : snapshot["policies"].as<JsonArrayConst>()) {
    const char *id = policy["id"] | "";
    if (idInList(exemptIds, id)) continue;
    JsonArrayConst resources = policy["resources"].as<JsonArrayConst>();
    UnifiCallResult putResult = unifiPutPolicyResources(policy, resources);
    if (!putResult.ok) {
      fail(String("could not restore policy ") + id + ": " + putResult.message);
      return false;
    }
    restored++;
  }

  // Return every door to its configured schedule. This also discards any
  // manual lock rule an operator set before the lockdown, which is the safer
  // default coming out of an emergency. On failure the snapshot is kept and
  // the whole restore retries; the policy PUTs above are idempotent.
  if (!applyDoorLockRule("reset", "reset")) return false;

  LittleFS.remove(SNAPSHOT_PATH);
  setFullyEngaged(false);
  LOGI(kTag, "LOCKDOWN LIFTED - restored resources on %lu policies, door schedules "
             "reinstated, snapshot removed",
       static_cast<unsigned long>(restored));
  return true;
}

}  // namespace

void lockdownBegin() {
  g_stateReady = g_state.begin(kStateNamespace, false);
  if (!g_stateReady) {
    LOGE(kTag, "could not open NVS namespace '%s'", kStateNamespace);
  } else {
    g_fullyEngaged = g_state.getBool(kFullyEngagedKey, false);
  }

  if (snapshotExists()) {
    LOGW(kTag, "booted with a policy snapshot on flash (fully_engaged=%s); "
               "the button state decides whether it is re-applied or restored",
         g_fullyEngaged ? "true" : "false");
  } else {
    LOGI(kTag, "booted with no snapshot; controller policies are untouched");
  }
}

void lockdownTick() {
  // No decision of either kind before the button has settled: acting on the
  // unsettled boot reading could engage a phantom lockdown, or, with a snapshot
  // on flash and the button genuinely still held, restore one that should stand.
  if (!buttonStateKnown()) return;
  bool desired = buttonEngaged();
  // Lockdown wanted: settled only once the clearing pass has finished. Normal
  // wanted: settled only once no snapshot remains, so a PARTIAL engage (some
  // policies cleared, then a failure) is still rolled back on release instead
  // of stranding those policies with their doors cleared.
  bool settled = desired ? (snapshotExists() && g_fullyEngaged) : !snapshotExists();
  if (settled) {
    if (g_attempts) {
      g_attempts = 0;
      g_lastError = "";
    }
    g_waiting = false;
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
  if (!snapshotExists()) return LOCKDOWN_NORMAL;
  return g_fullyEngaged ? LOCKDOWN_ENGAGED : LOCKDOWN_PARTIAL;
}

const char *lockdownStateName() {
  switch (lockdownCurrentState()) {
    case LOCKDOWN_ENGAGED: return "ENGAGED";
    case LOCKDOWN_PARTIAL: return "PARTIAL (transition incomplete, retrying)";
    case LOCKDOWN_WAITING: return "WAITING (config or link missing)";
    default: return "NORMAL";
  }
}

String lockdownLastError() { return g_lastError; }

uint32_t lockdownFailedAttempts() { return g_attempts; }
