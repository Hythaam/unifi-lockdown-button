// UnifiAccess.h - minimal client for the UniFi Access developer API.
//
// Only three operations are needed:
//   GET  /api/v1/developer/access_policies          list policies + resources
//   PUT  /api/v1/developer/access_policies/{id}     replace a policy's resources
//
// An access policy's `resources` array is the set of doors and door groups the
// policy applies to. Clearing it removes that policy from every door and door
// group without deleting the policy itself, which is what the lockdown button
// does to every policy except the configured lockdown policy.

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

// Base URL in use, for the status/help output. Contains no credentials.
String unifiBaseUrl();
