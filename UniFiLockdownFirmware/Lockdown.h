// Lockdown.h - drives the controller between normal and lockdown states.
//
// The snapshot file on flash is the source of truth for "the controller has
// been modified by this device". Its presence survives a power cycle, so a
// reboot in the middle of a lockdown still restores the original policies once
// the button is released.

#pragma once

#include <Arduino.h>

enum LockdownState {
  LOCKDOWN_NORMAL,      // no snapshot on flash, nothing to undo
  LOCKDOWN_ENGAGED,     // snapshot taken, all non-lockdown policies cleared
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
uint32_t lockdownFailedAttempts();
