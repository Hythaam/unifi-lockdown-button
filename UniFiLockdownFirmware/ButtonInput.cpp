#include "ButtonInput.h"

#include "Config.h"
#include "Logger.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "button";

bool g_debounced = false;      // true == pressed (lockdown requested)
bool g_known = false;          // false until the first debounce window passes in loop()
int g_lastRawLevel = -1;       // -1: no sample yet, so the first tick starts a window
uint32_t g_lastChangeMs = 0;
bool g_overrideActive = false;
bool g_overrideValue = false;
bool g_initialised = false;

// With INPUT_PULLUP the pin reads LOW when the contact is closed.
// Normally-open button: idle open (HIGH), pressed closes (LOW).
// Normally-closed button: idle closed (LOW), pressed opens (HIGH).
bool levelMeansPressedIn(const String &mode, int level) {
  return mode == "nc" ? (level == HIGH) : (level == LOW);
}

bool levelMeansPressed(int level) { return levelMeansPressedIn(configGet(PARAM_BUTTON), level); }

}  // namespace

// The state is deliberately not decided here. A read taken straight after the
// pull-up is enabled is not trustworthy: on boots after a USB or watchdog reset
// G44 read LOW (pressed) here and only went HIGH by the time loop() polled it,
// which left a phantom press standing for the whole of setup() (~2.3 s, mostly
// ethernet bring-up). It did nothing only because DHCP had not finished. The
// state becomes known after the first full debounce window in loop(), once all
// of setup() is done; lockdownTick() takes no action until then.
void buttonBegin() {
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  g_initialised = true;
  LOGI(kTag, "G%d initialised, contact mode=%s, raw level at init=%s (not trusted; "
             "state settles after %d ms of stable polling)",
       PIN_BUTTON, configGet(PARAM_BUTTON).c_str(),
       digitalRead(PIN_BUTTON) == HIGH ? "HIGH" : "LOW", BUTTON_DEBOUNCE_MS);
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
  if (!g_known) {
    g_known = true;
    g_debounced = pressed;
    LOGI(kTag, "hardware button settled %s at boot (G%d level=%s, mode=%s)",
         pressed ? "PRESSED" : "released", PIN_BUTTON, level == HIGH ? "HIGH" : "LOW",
         configGet(PARAM_BUTTON).c_str());
    return;
  }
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

bool buttonStateKnown() { return g_overrideActive || g_known; }

bool buttonOverrideActive() { return g_overrideActive; }

bool buttonOverrideValue() { return g_overrideValue; }

bool buttonReadsPressedIn(const String &mode) {
  return levelMeansPressedIn(mode, digitalRead(PIN_BUTTON));
}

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
