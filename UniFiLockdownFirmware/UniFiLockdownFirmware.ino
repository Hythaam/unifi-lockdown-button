// UniFiLockdown - M5Stack M5UnitPoEP4 (ESP32-P4)
//
// Holds a wired button on G44. While the button is pressed, every UniFi Access
// policy except the configured lockdown policy has its door / door-group
// resources cleared, after the originals have been snapshotted to flash. When
// the button is released the snapshot is written back.
//
// Configuration and logs live in flash and survive power cycles. Everything is
// driven over the USB serial console; see README.md.

#include <LittleFS.h>

#include "ButtonInput.h"
#include "Config.h"
#include "Console.h"
#include "Lockdown.h"
#include "Logger.h"
#include "Net.h"
#include "StatusLed.h"
#include "UnifiAccess.h"
#include "hw_config.h"

namespace {
constexpr const char *kTag = "main";
bool g_lastConfigComplete = false;
bool g_configStateKnown = false;
}  // namespace

void setup() {
  Serial.setTxBufferSize(SERIAL_TX_BUFFER_BYTES);  // must precede begin()
  Serial.begin(SERIAL_BAUD);

  // LittleFS holds both the log files and the policy snapshot; format on first
  // boot so a fresh board comes up usable.
  bool fsOk = LittleFS.begin(true);

  logBegin();
  if (!fsOk) {
    LOGE(kTag, "LittleFS mount failed - logs and policy snapshots will not persist");
  }

  LOGI(kTag, "%s %s starting (boot #%lu)", FW_NAME, FW_VERSION,
       static_cast<unsigned long>(logBootId()));

  configBegin();
  ledBegin();
  buttonBegin();
  consoleBegin();
  unifiBegin();
  lockdownBegin();
  netBegin();

  g_lastConfigComplete = configIsComplete();
  g_configStateKnown = true;
  ledSetPattern(g_lastConfigComplete ? LED_PATTERN_ACTIVE : LED_PATTERN_UNCONFIGURED);
  if (!g_lastConfigComplete) {
    LOGW(kTag, "configuration incomplete, waiting for: %s", configMissingSummary().c_str());
  }
}

void loop() {
  consoleTick();
  buttonTick();
  netTick();

  // The LED distinguishes "configured and running" from "waiting to be told
  // where the controller is".
  bool complete = configIsComplete();
  if (!g_configStateKnown || complete != g_lastConfigComplete) {
    g_lastConfigComplete = complete;
    g_configStateKnown = true;
    ledSetPattern(complete ? LED_PATTERN_ACTIVE : LED_PATTERN_UNCONFIGURED);
    LOGI(kTag, "configuration is now %s", complete ? "COMPLETE - device active"
                                                   : "INCOMPLETE - device idle");
  }

  ledTick();
  lockdownTick();
  logTick();
}
