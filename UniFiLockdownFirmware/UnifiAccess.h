// UnifiAccess.h - minimal client for the UniFi Access developer API.
//
// Operations used (section numbers are the UniFi Access API reference's):
//   GET  /api/v1/developer/access_policies          list policies + resources  (view:policy)
//   PUT  /api/v1/developer/access_policies/{id}     replace a policy's resources (edit:policy)
//   GET  /api/v1/developer/doors                    list doors                 (view:space)
//   GET  /api/v1/developer/doors/{id}/lock_rule     current lock rule, §7.11   (view:space)
//   PUT  /api/v1/developer/doors/{id}/lock_rule     set a lock rule, §7.10     (edit:space)
//
// The token therefore needs Access Policy (edit) and Locations (edit) in the
// UniFi Access token dialog; "space" in the reference is "Locations" there. A
// token without Locations got HTTP 401 on lock_rule calls (the reference says
// 403). Permissions cannot be edited after a token is created.
//
// An access policy's `resources` array is the set of doors and door groups the
// policy applies to. Clearing it removes that policy from every door and door
// group without deleting the policy itself, which is what the lockdown button
// does to every policy except the configured exempt policies.
//
// Clearing policies alone is not a physical lockdown: a door sitting on an
// unlock schedule never consults a badge policy and stays open (verified on a
// live UDM-Pro). Lock rules close that gap, but they differ in a way the
// reference does not document - observed on the live controller, 2026-10:
//   keep_lock   holds the door locked and refuses EVERY badge, exempt ones
//               included. Not usable here.
//   lock_now    ends an active unlock-schedule window and any temporary unlock
//               (§7.10), leaving badge access to the access policies. This is
//               what the lockdown uses.
//   lock_early  ends only an active unlock-schedule window (§7.10).
//   reset       ends a temporary unlock; not applicable to lock_early (§7.10).
//   custom      unlocks for `interval` minutes; used to reopen a door whose
//               window is still running when the lockdown lifts.
// The building-wide emergency lockdown (§7.12) also refused exempt badges, and
// the reference offers no way to exempt anyone from it.
//
// Lock-rule PUTs are slow - 6-7 s each, apparently a round trip to the door
// hub - against ~0.3 s for policy PUTs, so Lockdown.cpp issues them in
// parallel. Every function here is safe to call from several tasks at once.

#pragma once

#include <ArduinoJson.h>

struct UnifiCallResult {
  bool ok = false;
  int httpCode = 0;
  String message;
};

// GET lock_rule response. `type` is "schedule" (in an unlock window right
// now), "keep_lock", "keep_unlock", "custom" or "lock_early", or empty when no
// rule or window is active. `endedTime` is when that state ends, in Unix
// seconds; keep_* rules report a far-future time.
struct UnifiLockRule {
  String type;
  uint32_t endedTime = 0;
};

// Populates doc with {"data": [ {id, name, schedule_id, resources[]} , ... ] }.
// A response filter keeps only those fields so the document stays small.
UnifiCallResult unifiFetchPolicies(JsonDocument &doc);

// Writes `resources` onto the policy, keeping its name and schedule.
UnifiCallResult unifiPutPolicyResources(JsonObjectConst policy, JsonArrayConst resources);

// Populates doc with {"data": [ {id, name, is_bind_hub, door_lock_relay_status} , ... ] }.
UnifiCallResult unifiFetchDoors(JsonDocument &doc);

UnifiCallResult unifiGetDoorLockRule(const char *doorId, UnifiLockRule &out);

// Whether the door's lock relay is released right now (GET /doors/{id},
// door_lock_relay_status). A door can be in an unlock window and still
// locked - a "first person in" schedule waits for a designated badge.
UnifiCallResult unifiGetDoorRelayUnlocked(const char *doorId, bool &unlocked);

// Sets a door's lock rule (see the table above). `intervalMinutes` is sent
// only with "custom".
UnifiCallResult unifiSetDoorLockRule(const char *doorId, const char *ruleType,
                                     uint32_t intervalMinutes = 0);

// Base URL in use, for the status/help output. Contains no credentials.
String unifiBaseUrl();

// Call once at boot, before any request. With PSRAM present, mbedTLS is
// pointed at it: the Arduino core builds mbedTLS to allocate from internal RAM
// only, where a TLS session takes ~60 KB and five or six at once exhaust it.
void unifiBegin();

// True once unifiBegin() has moved TLS allocations to PSRAM.
bool unifiTlsInPsram();
