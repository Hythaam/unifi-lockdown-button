// Config.h - NVS-backed configuration parameters and their metadata.

#pragma once

#include <Arduino.h>

enum ParamId {
  PARAM_BUTTON = 0,
  PARAM_UNIFI_IP,
  PARAM_UNIFI_HOSTNAME,
  PARAM_UNIFI_USE_HOSTNAME,
  PARAM_UNIFI_API_KEY,
  PARAM_LOCKDOWN_EXEMPT_POLICY_IDS,
  PARAM_COUNT
};

enum ParamType { PT_ENUM, PT_BOOL, PT_IPV4, PT_STRING };

struct ParamDef {
  const char *name;         // name used on the wire, e.g. "unifi_ip"
  const char *nvsKey;       // NVS keys are capped at 15 chars
  const char *description;  // shown by `config get`
  const char *sample;       // shown by `config get`
  const char *defaultValue;
  ParamType type;
  const char *allowed;  // comma-separated list for PT_ENUM / PT_BOOL
  bool secret;          // never echoed back or written to the log
};

void configBegin();

const ParamDef *configParams();
const ParamDef *configFindParam(const String &name);
int configParamIndex(const ParamDef *def);

String configGet(ParamId id);
bool configGetBool(ParamId id);

// Validates and stores. On failure `error` explains why and nothing is written.
bool configSet(ParamId id, const String &value, String &error);

// True when every parameter needed to talk to the controller is populated.
bool configIsComplete();

// Comma-separated list of missing required parameters; empty when complete.
String configMissingSummary();

// Whether this parameter is required given the current value of
// unifi_use_hostname.
bool configIsRequired(ParamId id);

// Renders one parameter (or all of them when id == PARAM_COUNT) in the format
// `config get` returns. Secrets are reported as set/unset only.
void configRender(Print &out, int id);

// Effective controller host: hostname or IP depending on unifi_use_hostname.
String configControllerHost();
