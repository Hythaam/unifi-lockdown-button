#include "ButtonInput.h"

#include "Config.h"
#include "Logger.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "button";

bool g_debounced = false;      // true == pressed (lockdown requested)
int g_lastRawLevel = HIGH;
uint32_t g_lastChangeMs = 0;
bool g_overrideActive = false;
bool g_overrideValue = false;
bool g_initialised = false;

// With INPUT_PULLUP the pin reads LOW when the contact is closed.
// Normally-open button: idle open (HIGH), pressed closes (LOW).
// Normally-closed button: idle closed (LOW), pressed opens (HIGH).
bool levelMeansPressed(int level) {
  bool normallyClosed = configGet(PARAM_BUTTON) == "nc";
  return normallyClosed ? (level == HIGH) : (level == LOW);
}

}  // namespace

void buttonBegin() {
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  g_lastRawLevel = digitalRead(PIN_BUTTON);
  g_debounced = levelMeansPressed(g_lastRawLevel);
  g_lastChangeMs = millis();
  g_initialised = true;
  LOGI(kTag, "G%d initialised, contact mode=%s, initial state=%s", PIN_BUTTON,
       configGet(PARAM_BUTTON).c_str(), g_debounced ? "pressed" : "released");
}

void buttonTick() {
  if (!g_initialised) return;

  int level = digitalRead(PIN_BUTTON);
  if (level != g_lastRawLevel) {
    g_lastRawLevel = level;
    g_lastChangeMs = millis();
    return;
  }
  if (millis() - g_lastChangeMs < BUTTON_DEBOUNCE_MS) return;

  bool pressed = levelMeansPressed(level);
  if (pressed != g_debounced) {
    g_debounced = pressed;
    LOGI(kTag, "hardware button %s (G%d level=%s, mode=%s)",
         pressed ? "PRESSED" : "RELEASED", PIN_BUTTON, level == HIGH ? "HIGH" : "LOW",
         configGet(PARAM_BUTTON).c_str());
    if (g_overrideActive) {
      LOGW(kTag, "simulation override is active; hardware change has no effect until test_lockdown_clear");
    }
  }
}

bool buttonEngaged() { return g_overrideActive ? g_overrideValue : g_debounced; }

bool buttonHardwareEngaged() { return g_debounced; }

bool buttonOverrideActive() { return g_overrideActive; }

void buttonSetOverride(bool engaged) {
  bool changed = !g_overrideActive || g_overrideValue != engaged;
  g_overrideActive = true;
  g_overrideValue = engaged;
  if (changed) {
    LOGI(kTag, "simulated button %s via serial command", engaged ? "PRESSED" : "RELEASED");
  }
}

void buttonClearOverride() {
  if (!g_overrideActive) return;
  g_overrideActive = false;
  LOGI(kTag, "simulation cleared; following hardware input (currently %s)",
       g_debounced ? "pressed" : "released");
}

const char *buttonSourceName() { return g_overrideActive ? "simulated" : "hardware"; }
