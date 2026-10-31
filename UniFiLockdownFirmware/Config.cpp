#include "Config.h"

#include <Preferences.h>

#include "Logger.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "config";
constexpr const char *kNamespace = "lockdowncfg";

Preferences g_prefs;
bool g_ready = false;

const ParamDef kParams[PARAM_COUNT] = {
    {"button", "button",
     "Contact type of the lockdown button on G44. 'no' = normally open (idle "
     "open, pressed shorts to GND). 'nc' = normally closed (idle shorted, "
     "pressed opens the circuit).",
     "no", "no", PT_ENUM, "no,nc", false},

    {"unifi_ip", "unifi_ip",
     "IPv4 address of the UniFi Access controller. Used for every API call "
     "unless unifi_use_hostname is true.",
     "192.0.2.10", "", PT_IPV4, nullptr, false},

    {"unifi_hostname", "unifi_host",
     "DNS name of the UniFi Access controller. Only used when "
     "unifi_use_hostname is true; requires working DNS on the DHCP lease.",
     "unifi.example.internal", "", PT_STRING, nullptr, false},

    {"unifi_use_hostname", "use_host",
     "true = address the controller by unifi_hostname. false = address it by "
     "unifi_ip.",
     "false", "false", PT_BOOL, "true,false", false},

    {"unifi_api_key", "api_key",
     "UniFi Access API token (Settings > General > Advanced > API Token), "
     "created with the Access Policy (edit) and Locations (edit) permissions. "
     "Stored in NVS and never echoed back or written to the log.",
     "<22-character token from the UniFi Access console>", "", PT_STRING,
     nullptr, true},

    {"lockdown_exempt_policy_ids", "ld_policy",
     "Comma-separated IDs of the access policies that stay in force during a "
     "lockdown, e.g. the security team policy and the admin policy. Every "
     "other policy has its door / door-group resources cleared while the "
     "button is held, and restored when it is released. Each listed policy "
     "should use an Always schedule, or its holders lose access outside that "
     "schedule during a lockdown.",
     "6b1f2c40-0e4a-4a11-9d0e-2f7a9c5b1234,9c0d11a2-3e55-4f00-8a21-77b1c2d3e4f5",
     "", PT_STRING, nullptr, false},
};

bool parseBool(const String &raw, bool &out) {
  if (raw == "true" || raw == "1" || raw == "yes" || raw == "on") {
    out = true;
    return true;
  }
  if (raw == "false" || raw == "0" || raw == "no" || raw == "off") {
    out = false;
    return true;
  }
  return false;
}

bool enumContains(const char *allowed, const String &value) {
  String list(allowed);
  int start = 0;
  while (start <= static_cast<int>(list.length())) {
    int comma = list.indexOf(',', start);
    String item = comma < 0 ? list.substring(start) : list.substring(start, comma);
    if (item == value) return true;
    if (comma < 0) break;
    start = comma + 1;
  }
  return false;
}

}  // namespace

void configBegin() {
  g_ready = g_prefs.begin(kNamespace, false);
  if (!g_ready) {
    LOGE(kTag, "could not open NVS namespace '%s'; config will not persist", kNamespace);
  }
}

const ParamDef *configParams() { return kParams; }

const ParamDef *configFindParam(const String &name) {
  for (int i = 0; i < PARAM_COUNT; i++) {
    if (name.equalsIgnoreCase(kParams[i].name)) return &kParams[i];
  }
  return nullptr;
}

int configParamIndex(const ParamDef *def) {
  if (!def) return -1;
  return static_cast<int>(def - kParams);
}

String configGet(ParamId id) {
  const ParamDef &p = kParams[id];
  if (!g_ready) return String(p.defaultValue);
  return g_prefs.getString(p.nvsKey, p.defaultValue);
}

bool configGetBool(ParamId id) {
  bool out = false;
  parseBool(configGet(id), out);
  return out;
}

bool configSet(ParamId id, const String &value, String &error) {
  const ParamDef &p = kParams[id];
  String v = value;
  v.trim();

  switch (p.type) {
    case PT_ENUM:
    case PT_BOOL: {
      v.toLowerCase();
      if (p.type == PT_BOOL) {
        bool parsed = false;
        if (!parseBool(v, parsed)) {
          error = String("expected one of: ") + p.allowed;
          return false;
        }
        v = parsed ? "true" : "false";
      } else if (!enumContains(p.allowed, v)) {
        error = String("expected one of: ") + p.allowed;
        return false;
      }
      break;
    }
    case PT_IPV4: {
      IPAddress probe;
      if (!probe.fromString(v)) {
        error = "expected a dotted-quad IPv4 address";
        return false;
      }
      break;
    }
    case PT_STRING: {
      if (v.length() == 0) {
        error = "value must not be empty";
        return false;
      }
      if (v.length() > 255) {
        error = "value must be 255 characters or fewer";
        return false;
      }
      break;
    }
  }

  if (!g_ready) {
    error = "NVS unavailable; value not stored";
    return false;
  }
  if (g_prefs.putString(p.nvsKey, v) == 0 && v.length() > 0) {
    error = "NVS write failed";
    return false;
  }

  // Deliberately logs the parameter name only for secrets.
  if (p.secret) {
    LOGI(kTag, "set %s (value hidden, %u chars)", p.name, v.length());
  } else {
    LOGI(kTag, "set %s = %s", p.name, v.c_str());
  }
  return true;
}

bool configIsRequired(ParamId id) {
  switch (id) {
    case PARAM_UNIFI_API_KEY:
    case PARAM_LOCKDOWN_EXEMPT_POLICY_IDS:
      return true;
    case PARAM_UNIFI_HOSTNAME:
      return configGetBool(PARAM_UNIFI_USE_HOSTNAME);
    case PARAM_UNIFI_IP:
      return !configGetBool(PARAM_UNIFI_USE_HOSTNAME);
    default:
      return false;  // button and unifi_use_hostname both have defaults
  }
}

bool configIsComplete() {
  for (int i = 0; i < PARAM_COUNT; i++) {
    ParamId id = static_cast<ParamId>(i);
    if (configIsRequired(id) && configGet(id).length() == 0) return false;
  }
  return true;
}

String configMissingSummary() {
  String missing;
  for (int i = 0; i < PARAM_COUNT; i++) {
    ParamId id = static_cast<ParamId>(i);
    if (configIsRequired(id) && configGet(id).length() == 0) {
      if (missing.length()) missing += ", ";
      missing += kParams[i].name;
    }
  }
  return missing;
}

String configControllerHost() {
  return configGetBool(PARAM_UNIFI_USE_HOSTNAME) ? configGet(PARAM_UNIFI_HOSTNAME)
                                                 : configGet(PARAM_UNIFI_IP);
}

static void renderOne(Print &out, int i) {
  const ParamDef &p = kParams[i];
  String value = configGet(static_cast<ParamId>(i));

  out.println(p.name);
  out.print(F("  description : "));
  out.println(p.description);
  out.print(F("  sample      : "));
  out.println(p.sample);
  out.print(F("  value       : "));
  if (value.length() == 0) {
    out.println(F("<not set>"));
  } else if (p.secret) {
    out.printf("<set, %u characters, hidden>\r\n", value.length());
  } else {
    out.println(value);
  }
  if (p.allowed) {
    out.print(F("  allowed     : "));
    out.println(p.allowed);
  }
  if (p.defaultValue && p.defaultValue[0]) {
    out.print(F("  default     : "));
    out.println(p.defaultValue);
  }
  out.print(F("  required    : "));
  if (configIsRequired(static_cast<ParamId>(i))) {
    out.println(value.length() ? F("yes (satisfied)") : F("yes (MISSING)"));
  } else {
    out.println(F("no"));
  }
  out.println();
}

void configRender(Print &out, int id) {
  if (id >= 0 && id < PARAM_COUNT) {
    renderOne(out, id);
    return;
  }
  for (int i = 0; i < PARAM_COUNT; i++) renderOne(out, i);
}
