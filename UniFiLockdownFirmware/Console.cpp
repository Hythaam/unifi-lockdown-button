#include "Console.h"

#include <esp_heap_caps.h>

#include "ButtonInput.h"
#include "Config.h"
#include "Lockdown.h"
#include "Logger.h"
#include "Net.h"
#include "StatusLed.h"
#include "UnifiAccess.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "console";
constexpr size_t kMaxLine = 512;

char g_line[kMaxLine];
size_t g_lineLen = 0;
bool g_wasConnected = false;
bool g_greeted = false;

String uptimeString() {
  uint32_t seconds = millis() / 1000;
  char buf[24];
  snprintf(buf, sizeof(buf), "%lud %02lu:%02lu:%02lu",
           static_cast<unsigned long>(seconds / 86400),
           static_cast<unsigned long>((seconds % 86400) / 3600),
           static_cast<unsigned long>((seconds % 3600) / 60),
           static_cast<unsigned long>(seconds % 60));
  return String(buf);
}

String configStatusString() {
  if (configIsComplete()) return "COMPLETE - device is active";
  return String("INCOMPLETE - waiting for: ") + configMissingSummary();
}

// Splits `line` into the first word and the remainder.
void splitFirst(const String &line, String &head, String &rest) {
  int space = line.indexOf(' ');
  if (space < 0) {
    head = line;
    rest = "";
    return;
  }
  head = line.substring(0, space);
  rest = line.substring(space + 1);
  rest.trim();
}

void handleConfig(const String &args, Print &out) {
  String verb, rest;
  splitFirst(args, verb, rest);
  verb.toLowerCase();

  if (verb == "get") {
    if (rest.length() == 0) {
      configRender(out, -1);
      return;
    }
    String name, extra;
    splitFirst(rest, name, extra);
    const ParamDef *def = configFindParam(name);
    if (!def) {
      out.printf("ERROR: unknown parameter '%s'\r\n\r\n", name.c_str());
      consolePrintHelp(out);
      return;
    }
    configRender(out, configParamIndex(def));
    return;
  }

  if (verb == "set") {
    if (rest.length() == 0) {
      out.println(F("ERROR: 'config set' needs a parameter and a value."));
      out.println(F("       usage: config set <parameter> <value>"));
      out.println();
      consolePrintHelp(out);
      return;
    }
    String name, value;
    splitFirst(rest, name, value);
    const ParamDef *def = configFindParam(name);
    if (!def) {
      out.printf("ERROR: unknown parameter '%s'\r\n\r\n", name.c_str());
      consolePrintHelp(out);
      return;
    }
    if (value.length() == 0) {
      out.printf("ERROR: no value given for '%s'\r\n", def->name);
      out.println(F("       usage: config set <parameter> <value>"));
      out.println();
      consolePrintHelp(out);
      return;
    }
    ParamId id = static_cast<ParamId>(configParamIndex(def));
    if (id == PARAM_BUTTON) {
      // A contact-mode change reinterprets the line at once. Swapping a
      // normally-open switch for a normally-closed one (or the reverse) has a
      // moment where the wiring and the mode disagree, and that reads as a
      // press: a real lockdown. Refuse it unless a simulation holds the state.
      String mode = value;
      mode.trim();
      mode.toLowerCase();
      if ((mode == "no" || mode == "nc") && mode != configGet(PARAM_BUTTON) &&
          !buttonOverrideActive() && buttonReadsPressedIn(mode)) {
        out.printf("ERROR: refusing to set button %s: G%d as wired now would read PRESSED in "
                   "that mode and start a real lockdown at once.\r\n",
                   mode.c_str(), PIN_BUTTON);
        out.println(F("       To change the switch or its mode safely: test_lockdown_lift, swap or"));
        out.println(F("       rewire the switch, config set button <mode>, check that 'status' shows"));
        out.println(F("       the hardware released, then test_lockdown_clear."));
        return;
      }
    }
    String error;
    if (!configSet(id, value, error)) {
      out.printf("ERROR: could not set %s: %s\r\n\r\n", def->name, error.c_str());
      configRender(out, configParamIndex(def));
      return;
    }
    out.printf("OK: %s updated.\r\n\r\n", def->name);
    configRender(out, configParamIndex(def));
    return;
  }

  out.printf("ERROR: unknown config subcommand '%s'\r\n\r\n", verb.c_str());
  consolePrintHelp(out);
}

void dispatch(const String &line, Print &out) {
  String cmd, args;
  splitFirst(line, cmd, args);
  String lower = cmd;
  lower.toLowerCase();

  if (lower == "help" || lower == "?") {
    consolePrintHelp(out);
  } else if (lower == "status") {
    consolePrintStatus(out);
  } else if (lower == "getlogs") {
    out.println(F("----- BEGIN LOG -----"));
    logDumpTo(out);
    out.println(F("----- END LOG -----"));
    out.printf("(%u of %lu bytes held on flash)\r\n", logUsedBytes(),
               static_cast<unsigned long>(LOG_CAPACITY_BYTES));
  } else if (lower == "clearlogs") {
    logClear();
    LOGI(kTag, "log cleared by serial command");
    out.println(F("OK: log cleared."));
  } else if (lower == "config") {
    handleConfig(args, out);
  } else if (lower == "policies") {
    if (!configIsComplete()) {
      out.printf("ERROR: configuration incomplete (missing: %s)\r\n",
                 configMissingSummary().c_str());
      return;
    }
    if (!netIsUp()) {
      out.printf("ERROR: ethernet is %s\r\n", netStatusLine().c_str());
      return;
    }
    JsonDocument doc;
    UnifiCallResult r = unifiFetchPolicies(doc);
    if (!r.ok) {
      out.printf("ERROR: %s\r\n", r.message.c_str());
      return;
    }
    out.println(F("Access policies on the controller (copy IDs verbatim):"));
    for (JsonObjectConst policy : doc["data"].as<JsonArrayConst>()) {
      const char *id = policy["id"] | "";
      const char *name = policy["name"] | "<unnamed>";
      size_t doors = policy["resources"].as<JsonArrayConst>().size();
      out.printf("  %s  %-34s %2u door bindings  %s\r\n", id, name,
                 static_cast<unsigned>(doors),
                 lockdownIsExempt(id) ? "[EXEMPT - survives lockdown]"
                                      : "[cleared during lockdown]");
    }
    out.println(F("Set exemptions with: config set lockdown_exempt_policy_ids <id>,<id>,..."));
  } else if (lower == "doors") {
    if (!configIsComplete() || !netIsUp()) {
      out.println(F("ERROR: configuration incomplete or ethernet down"));
      return;
    }
    out.println(F("Reading every hub-bound door (read-only)..."));
    lockdownPrintDoors(out);
  } else if (lower == "test_lockdown_set") {
    buttonSetOverride(true);
    out.println(F("OK: simulating button PRESSED. Lockdown will engage on the next tick."));
    out.println(F("    Use test_lockdown_clear to return to the real G44 input."));
  } else if (lower == "test_lockdown_lift") {
    buttonSetOverride(false);
    out.println(F("OK: simulating button RELEASED. Any lockdown is lifted on the next tick."));
    out.println(F("    Use test_lockdown_clear to return to the real G44 input."));
  } else if (lower == "test_lockdown_clear") {
    // Ending a "released" simulation while the real switch reads pressed would
    // start a real lockdown - e.g. after a switch swap with the wrong mode set.
    String arg = args;
    arg.trim();
    arg.toLowerCase();
    if (buttonOverrideActive() && !buttonOverrideValue() && buttonHardwareEngaged() &&
        arg != "force") {
      out.printf("ERROR: G%d reads PRESSED (contact mode %s); clearing the simulation now would "
                 "start a real lockdown.\r\n",
                 PIN_BUTTON, configGet(PARAM_BUTTON).c_str());
      out.println(F("       Check the switch and its contact mode, or run 'test_lockdown_clear force'"));
      out.println(F("       if a lockdown is what you want."));
      return;
    }
    buttonClearOverride();
    out.printf("OK: simulation cleared. Following G%d, currently %s.\r\n", PIN_BUTTON,
               buttonHardwareEngaged() ? "pressed" : "released");
  } else {
    out.printf("ERROR: unknown command '%s'\r\n\r\n", cmd.c_str());
    consolePrintHelp(out);
  }
}

}  // namespace

void consoleBegin() {
  g_lineLen = 0;
  g_wasConnected = false;
  g_greeted = false;
}

void consolePrintStatus(Print &out) {
  out.printf("ethernet : %s\r\n", netStatusLine().c_str());
  out.printf("config   : %s\r\n", configStatusString().c_str());
  out.printf("button   : %s (source: %s, G%d, contact mode %s)\r\n",
             !buttonStateKnown() ? "settling" : buttonEngaged() ? "PRESSED" : "released",
             buttonSourceName(), PIN_BUTTON,
             configGet(PARAM_BUTTON).c_str());
  out.printf("lockdown : %s\r\n", lockdownStateName());
  String doors = lockdownDoorSummary();
  if (doors.length()) out.printf("doors    : %s\r\n", doors.c_str());
  String controller = unifiBaseUrl();
  out.printf("api base : %s\r\n", controller.length() ? controller.c_str() : "<not configured>");
  String err = lockdownLastError();
  if (err.length()) {
    out.printf("last err : %s (%lu failed attempts)\r\n", err.c_str(),
               static_cast<unsigned long>(lockdownFailedAttempts()));
  }
  out.printf("led      : %s\r\n", ledCurrentPattern() == LED_PATTERN_ACTIVE
                                      ? "active pattern (0.5s on / 3s off)"
                                      : "unconfigured pattern (0.25/0.25/0.25/1.0)");
  out.printf("log      : %u of %lu bytes used\r\n", logUsedBytes(),
             static_cast<unsigned long>(LOG_CAPACITY_BYTES));
  out.printf("memory   : internal %u bytes free, largest block %u, lowest since boot %u\r\n",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
  out.printf("psram    : %u bytes total, %u free (TLS %s)\r\n",
             heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             unifiTlsInPsram() ? "here" : "in internal RAM");
}

void consolePrintHelp(Print &out) {
  out.println();
  out.printf("=== %s %s ===\r\n", FW_NAME, FW_VERSION);
  out.printf("boot #%lu, uptime %s\r\n", static_cast<unsigned long>(logBootId()),
             uptimeString().c_str());
  out.println();
  consolePrintStatus(out);
  out.println();
  out.println(F("COMMANDS"));
  out.println(F("  help                            Show this message plus current device status."));
  out.println(F("  status                          Show current device status only."));
  out.println(F("  policies                        List controller access policies: id, name, door bindings, exempt flag."));
  out.println(F("  doors                           Read every door's relay and lock rule in parallel, with timings (read-only)."));
  out.println(F("  getlogs                         Stream the persistent log, oldest line first."));
  out.println(F("                                  Rotating files under /logs, 1 MiB total;"));
  out.println(F("                                  the oldest file rolls off."));
  out.println(F("  clearlogs                       Delete every retained log file under /logs."));
  out.println(F("  config get                      Show every parameter with its description,"));
  out.println(F("                                  sample value and current value."));
  out.println(F("  config get <parameter>          Show one parameter."));
  out.println(F("  config set <parameter> <value>  Set a parameter, then print it back."));
  out.println(F("  test_lockdown_set               Simulate the button being PRESSED."));
  out.println(F("  test_lockdown_lift              Simulate the button being RELEASED."));
  out.println(F("  test_lockdown_clear [force]     Drop the simulation and follow G44 again. Refused"));
  out.println(F("                                  while a 'released' simulation masks a pressed"));
  out.println(F("                                  switch, unless 'force' is given."));
  out.println();
  out.println(F("PARAMETERS"));
  const ParamDef *params = configParams();
  for (int i = 0; i < PARAM_COUNT; i++) {
    String value = configGet(static_cast<ParamId>(i));
    const char *shown;
    String buf;
    if (value.length() == 0) {
      shown = "<not set>";
    } else if (params[i].secret) {
      shown = "<set, hidden>";
    } else {
      buf = value;
      shown = buf.c_str();
    }
    out.printf("  %-26s %s%s\r\n", params[i].name, shown,
               configIsRequired(static_cast<ParamId>(i)) && value.length() == 0 ? "  <-- REQUIRED"
                                                                               : "");
  }
  out.println();
  if (configIsComplete()) {
    out.println(F("This device is fully configured and active."));
  } else {
    out.printf("This device is NOT fully configured. Set these before it will act on the "
               "button: %s\r\n",
               configMissingSummary().c_str());
  }
  out.println(F("Run 'config get <parameter>' for a description and a sample value."));
  out.println();
}

void consoleTick() {
  // Native USB CDC reports when a terminal opens the port; a plain UART always
  // reads as connected, so the greeting goes out once at boot instead.
  bool connected = static_cast<bool>(Serial);
  if (connected && (!g_wasConnected || !g_greeted)) {
    g_greeted = true;
    LOGI(kTag, "serial client connected; sending help");
    consolePrintHelp(Serial);
  }
  g_wasConnected = connected;

  while (Serial.available()) {
    int c = Serial.read();
    if (c < 0) break;

    if (c == '\r' || c == '\n') {
      if (g_lineLen == 0) continue;
      g_line[g_lineLen] = '\0';
      String line(g_line);
      line.trim();
      g_lineLen = 0;
      if (line.length()) {
        Serial.printf("> %s\r\n", line.c_str());
        dispatch(line, Serial);
      }
      continue;
    }

    if (c == 8 || c == 127) {  // backspace / delete
      if (g_lineLen) g_lineLen--;
      continue;
    }

    if (g_lineLen < kMaxLine - 1) {
      g_line[g_lineLen++] = static_cast<char>(c);
    } else {
      g_lineLen = 0;
      Serial.println(F("ERROR: command line too long, input discarded."));
    }
  }
}
