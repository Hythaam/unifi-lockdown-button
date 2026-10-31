// Lockdown.h - drives the controller between normal and lockdown states.
//
// Two snapshots together are the source of truth for "the controller has been
// modified by this device", and both survive a power cycle:
//   /policies.json (LittleFS)     every policy's door bindings before clearing
//   lockdownst/doorsnap (NVS)     each door the lockdown locked, the rule it
//                                 was on and when that would have ended
// A reboot in the middle of a lockdown therefore still restores the policies
// and reopens the right doors once the button is released.

#pragma once

#include <Arduino.h>

enum LockdownState {
  LOCKDOWN_NORMAL,      // no snapshot on flash, nothing to undo
  LOCKDOWN_ENGAGED,     // open doors locked, all non-exempt policies cleared
  LOCKDOWN_PARTIAL,     // snapshot exists but the last transition did not finish
  LOCKDOWN_WAITING,     // a transition is wanted but config or link is missing
};

void lockdownBegin();
void lockdownTick();

// Whether this policy id is on the configured exempt list, i.e. it keeps its
// doors during a lockdown.
bool lockdownIsExempt(const char *policyId);

LockdownState lockdownCurrentState();
const char *lockdownStateName();
String lockdownLastError();

// "N held locked by the lockdown, ..." while a door snapshot exists, else empty.
String lockdownDoorSummary();

// Read-only: reads every hub-bound door's relay and lock rule on the worker
// pool and prints them with per-door and total timings. Changes nothing.
void lockdownPrintDoors(Print &out);
uint32_t lockdownFailedAttempts();
