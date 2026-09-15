#include "StatusLed.h"

#include "hw_config.h"

namespace {

struct BlinkStep {
  uint16_t onMs;
  uint16_t offMs;
};

// Each pattern is a loop of on/off steps.
const BlinkStep kActive[] = {{BLINK_ACTIVE_ON, BLINK_ACTIVE_OFF}};
const BlinkStep kUnconfigured[] = {
    {BLINK_UNCONFIGURED_ON, BLINK_UNCONFIGURED_OFF_SHORT},
    {BLINK_UNCONFIGURED_ON, BLINK_UNCONFIGURED_OFF_LONG},
};

LedPattern g_pattern = LED_PATTERN_OFF;
const BlinkStep *g_steps = nullptr;
uint8_t g_stepCount = 0;
uint8_t g_stepIndex = 0;
bool g_lit = false;
uint32_t g_phaseStartMs = 0;

void drive(bool on) {
#if STATUS_LED_MODE == STATUS_LED_RGB
  if (on) {
    neopixelWrite(PIN_STATUS_LED, STATUS_LED_RGB_R, STATUS_LED_RGB_G, STATUS_LED_RGB_B);
  } else {
    neopixelWrite(PIN_STATUS_LED, 0, 0, 0);
  }
#else
  digitalWrite(PIN_STATUS_LED, (on == (STATUS_LED_ACTIVE_HIGH != 0)) ? HIGH : LOW);
#endif
  g_lit = on;
}

}  // namespace

void ledBegin() {
#if STATUS_LED_MODE == STATUS_LED_GPIO
  pinMode(PIN_STATUS_LED, OUTPUT);
#endif
  drive(false);
  g_phaseStartMs = millis();
}

void ledSetPattern(LedPattern pattern) {
  if (pattern == g_pattern) return;
  g_pattern = pattern;
  g_stepIndex = 0;
  g_phaseStartMs = millis();

  switch (pattern) {
    case LED_PATTERN_ACTIVE:
      g_steps = kActive;
      g_stepCount = sizeof(kActive) / sizeof(kActive[0]);
      drive(true);
      break;
    case LED_PATTERN_UNCONFIGURED:
      g_steps = kUnconfigured;
      g_stepCount = sizeof(kUnconfigured) / sizeof(kUnconfigured[0]);
      drive(true);
      break;
    default:
      g_steps = nullptr;
      g_stepCount = 0;
      drive(false);
      break;
  }
}

LedPattern ledCurrentPattern() { return g_pattern; }

void ledTick() {
  if (!g_steps || g_stepCount == 0) return;
  uint32_t elapsed = millis() - g_phaseStartMs;
  const BlinkStep &step = g_steps[g_stepIndex];

  if (g_lit) {
    if (elapsed >= step.onMs) {
      drive(false);
      g_phaseStartMs += step.onMs;
    }
  } else {
    if (elapsed >= step.offMs) {
      g_phaseStartMs += step.offMs;
      g_stepIndex = (g_stepIndex + 1) % g_stepCount;
      drive(true);
    }
  }
}
