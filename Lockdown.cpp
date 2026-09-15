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
  out["lockdown_policy_id"] = configGet(PARAM_LOCKDOWN_POLICY_ID);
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

// Confirms the configured lockdown policy is actually present before we clear
// anything. Without this check a typo in lockdown_access_policy_id would strip
// every policy and leave nobody with door access.
bool lockdownPolicyPresent(JsonArrayConst policies, const String &lockdownId) {
  for (JsonObjectConst policy : policies) {
    if (lockdownId == (policy["id"] | "")) return true;
  }
  return false;
}

bool engage() {
  String lockdownId = configGet(PARAM_LOCKDOWN_POLICY_ID);

  if (!snapshotExists()) {
    JsonDocument fetched;
    UnifiCallResult fetchResult = unifiFetchPolicies(fetched);
    if (!fetchResult.ok) {
      fail(String("could not fetch access policies: ") + fetchResult.message);
      return false;
    }

    JsonArrayConst policies = fetched["data"].as<JsonArrayConst>();
    if (!lockdownPolicyPresent(policies, lockdownId)) {
      fail(String("lockdown_access_policy_id '") + lockdownId +
           "' was not found on the controller; refusing to clear any policy");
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

  uint32_t cleared = 0;
  uint32_t skipped = 0;
  for (JsonObjectConst policy : snapshot["policies"].as<JsonArrayConst>()) {
    const char *id = policy["id"] | "";
    if (lockdownId == id) {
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
  LOGI(kTag, "LOCKDOWN ENGAGED - cleared door/door-group resources on %lu policies, "
             "left %lu lockdown policy untouched",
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

  // Prefer the ID recorded when the snapshot was taken; if it was changed
  // since, the policy that was skipped then is still the one to skip now.
  const char *snapshotLockdownId = snapshot["lockdown_policy_id"] | "";
  String lockdownId = strlen(snapshotLockdownId) ? String(snapshotLockdownId)
                                                 : configGet(PARAM_LOCKDOWN_POLICY_ID);
  uint32_t restored = 0;
  for (JsonObjectConst policy : snapshot["policies"].as<JsonArrayConst>()) {
    const char *id = policy["id"] | "";
    if (lockdownId == id) continue;
    JsonArrayConst resources = policy["resources"].as<JsonArrayConst>();
    UnifiCallResult putResult = unifiPutPolicyResources(policy, resources);
    if (!putResult.ok) {
      fail(String("could not restore policy ") + id + ": " + putResult.message);
      return false;
    }
    restored++;
  }

  LittleFS.remove(SNAPSHOT_PATH);
  setFullyEngaged(false);
  LOGI(kTag, "LOCKDOWN LIFTED - restored resources on %lu policies, snapshot removed",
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
  bool desired = buttonEngaged();
  bool applied = snapshotExists() && g_fullyEngaged;
  if (desired == applied) {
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
