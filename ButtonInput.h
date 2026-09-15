// ButtonInput.h - debounced lockdown button on G44, with a serial-driven
// simulation override for testing.

#pragma once

#include <Arduino.h>

void buttonBegin();

// Call from loop(); debounces and logs edges.
void buttonTick();

// Effective state: the simulated value when an override is active, otherwise
// the debounced hardware state.
bool buttonEngaged();

// Raw debounced hardware state, ignoring any override.
bool buttonHardwareEngaged();

bool buttonOverrideActive();

// test_lockdown_set / test_lockdown_lift.
void buttonSetOverride(bool engaged);

// test_lockdown_clear - fall back to the real input.
void buttonClearOverride();

// "hardware" or "simulated".
const char *buttonSourceName();
