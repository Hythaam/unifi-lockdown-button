// UnifiAccess.h - minimal client for the UniFi Access developer API.
//
// Operations used:
//   GET  /api/v1/developer/access_policies          list policies + resources
//   PUT  /api/v1/developer/access_policies/{id}     replace a policy's resources
//   GET  /api/v1/developer/doors                    list doors
//   PUT  /api/v1/developer/doors/{id}/lock_rule     override a door's lock state
//
// An access policy's `resources` array is the set of doors and door groups the
// policy applies to. Clearing it removes that policy from every door and door
// group without deleting the policy itself, which is what the lockdown button
// does to every policy except the configured exempt policies.
//
// Clearing policies alone is not a physical lockdown: a door sitting on an
// unlock schedule never consults a badge policy and stays open (verified on a
// live UDM-Pro). The lock_rule call closes that: `keep_lock` overrides the
// unlock schedule and holds the door locked while still honouring valid badge
// credentials (so exempt policies keep working), and `reset` returns the door
// to its configured schedule.

#pragma once

#include <ArduinoJson.h>

struct UnifiCallResult {
  bool ok = false;
  int httpCode = 0;
  String message;
};

// Populates doc with {"data": [ {id, name, schedule_id, resources[]} , ... ] }.
// A response filter keeps only those fields so the document stays small.
UnifiCallResult unifiFetchPolicies(JsonDocument &doc);

// Writes `resources` onto the policy, keeping its name and schedule.
UnifiCallResult unifiPutPolicyResources(JsonObjectConst policy, JsonArrayConst resources);

// Populates doc with {"data": [ {id, name, is_bind_hub} , ... ] }.
UnifiCallResult unifiFetchDoors(JsonDocument &doc);

// Sets a door's lock rule: "keep_lock" to hold it locked over any unlock
// schedule, "reset" to return it to its configured schedule.
UnifiCallResult unifiSetDoorLockRule(const char *doorId, const char *ruleType);

// Base URL in use, for the status/help output. Contains no credentials.
String unifiBaseUrl();
