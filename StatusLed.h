// StatusLed.h - non-blocking blink pattern player for the status LED.

#pragma once

#include <Arduino.h>

enum LedPattern {
  // Configured and running: 0.5 s on, 3 s off.
  LED_PATTERN_ACTIVE,
  // Waiting for configuration: 0.25 on / 0.25 off / 0.25 on / 1.0 off.
  LED_PATTERN_UNCONFIGURED,
  LED_PATTERN_OFF,
};

void ledBegin();

// Idempotent; restarting the same pattern does not reset its phase.
void ledSetPattern(LedPattern pattern);

LedPattern ledCurrentPattern();

// Call from loop().
void ledTick();
