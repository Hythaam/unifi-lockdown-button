#include "UnifiAccess.h"

#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <esp_heap_caps.h>
#include <mbedtls/platform.h>
#include <esp_random.h>

#include "Config.h"
#include "Logger.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "unifi";
bool g_tlsInPsram = false;

// PSRAM first, internal RAM if PSRAM is full. heap_caps_free releases either.
void *tlsCalloc(size_t count, size_t size) {
  void *p = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_calloc(count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

// Builds the response filter once per call. Anything not listed here is
// discarded while parsing, which keeps a controller with many policies from
// exhausting RAM.
void buildPolicyFilter(JsonDocument &filter) {
  filter["code"] = true;
  filter["msg"] = true;
  JsonObject item = filter["data"].add<JsonObject>();
  item["id"] = true;
  item["name"] = true;
  item["schedule_id"] = true;
  item["resources"] = true;
}

// The controller presents a self-signed certificate. See README for the
// hardening note on pinning the controller CA instead.
void configureTls(NetworkClientSecure &client) {
  client.setInsecure();
  client.setTimeout(UNIFI_HTTP_TIMEOUT_MS / 1000);
}

bool payloadSucceeded(JsonDocument &doc, String &message) {
  const char *code = doc["code"] | "";
  if (strlen(code) == 0 || strcmp(code, "SUCCESS") == 0) return true;
  message = String("controller returned code=") + code + " msg=" + (doc["msg"] | "");
  return false;
}

// Appended to HTTP failures for the statuses the controller refuses with, so
// the log says what to check. A token missing a permission was answered 401 on
// the live controller, although the API reference documents 403 for that.
String httpHint(int code) {
  if (code == 401 || code == 403) {
    return " (token rejected or missing a permission; the lockdown needs Access Policy "
           "edit and Locations edit)";
  }
  if (code == 429) return " (controller rate limit)";
  return String();
}

}  // namespace

void unifiBegin() {
  if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) {
    LOGW(kTag, "no PSRAM; TLS sessions use internal RAM, which limits parallel calls");
    return;
  }
  g_tlsInPsram = mbedtls_platform_set_calloc_free(tlsCalloc, heap_caps_free) == 0;
  if (g_tlsInPsram) {
    LOGI(kTag, "TLS sessions allocate from PSRAM (%u bytes)",
         heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
  } else {
    LOGW(kTag, "could not point mbedTLS at PSRAM; TLS sessions use internal RAM");
  }
}

bool unifiTlsInPsram() { return g_tlsInPsram; }

String unifiBaseUrl() {
  String host = configControllerHost();
  if (host.length() == 0) return String();
  return String("https://") + host + ":" + UNIFI_API_PORT + UNIFI_API_BASE_PATH;
}

static UnifiCallResult unifiFetchPoliciesOnce(JsonDocument &doc) {
  UnifiCallResult result;
  String base = unifiBaseUrl();
  if (base.length() == 0) {
    result.message = "controller host not configured";
    return result;
  }

  String url = base + "/access_policies";
  NetworkClientSecure client;
  configureTls(client);

  HTTPClient http;
  // The controller answers HTTP/1.1 with Transfer-Encoding: chunked, and
  // getStream() below hands over the raw stream without de-chunking - the
  // parser then reads the first chunk-size line as a bare JSON number and the
  // real payload is lost. HTTP/1.0 forbids chunked framing (verified against
  // a UDM-Pro: it responds unchunked), so the stream stays parseable.
  http.useHTTP10(true);
  http.setTimeout(UNIFI_HTTP_TIMEOUT_MS);
  http.setConnectTimeout(UNIFI_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) {
    result.message = "could not open connection to " + url;
    return result;
  }
  // The API key is written straight into the header and never logged.
  http.addHeader("Authorization", String("Bearer ") + configGet(PARAM_UNIFI_API_KEY));
  http.addHeader("Accept", "application/json");

  LOGD(kTag, "GET %s/access_policies", base.c_str());
  result.httpCode = http.GET();
  if (result.httpCode != 200) {
    result.message = String("GET /access_policies returned HTTP ") + result.httpCode +
                     httpHint(result.httpCode);
    http.end();
    return result;
  }

  JsonDocument filter;
  buildPolicyFilter(filter);
  DeserializationError err =
      deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();

  if (err) {
    result.message = String("could not parse policy list: ") + err.c_str();
    return result;
  }
  if (!payloadSucceeded(doc, result.message)) return result;
  if (!doc["data"].is<JsonArray>()) {
    result.message = "policy list response had no data array";
    return result;
  }

  result.ok = true;
  LOGI(kTag, "fetched %u access policies", doc["data"].as<JsonArrayConst>().size());
  return result;
}

static UnifiCallResult unifiFetchDoorsOnce(JsonDocument &doc) {
  UnifiCallResult result;
  String base = unifiBaseUrl();
  if (base.length() == 0) {
    result.message = "controller host not configured";
    return result;
  }

  String url = base + "/doors";
  NetworkClientSecure client;
  configureTls(client);

  HTTPClient http;
  // Same chunked-encoding constraint as unifiFetchPolicies: getStream() is
  // parsed raw, so the request must be HTTP/1.0 to keep the body unchunked.
  http.useHTTP10(true);
  http.setTimeout(UNIFI_HTTP_TIMEOUT_MS);
  http.setConnectTimeout(UNIFI_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) {
    result.message = "could not open connection to " + url;
    return result;
  }
  http.addHeader("Authorization", String("Bearer ") + configGet(PARAM_UNIFI_API_KEY));
  http.addHeader("Accept", "application/json");

  // Not logged on success: the door list is refreshed every minute in the
  // background, which would otherwise roll the log over in days.
  result.httpCode = http.GET();
  if (result.httpCode != 200) {
    result.message = String("GET /doors returned HTTP ") + result.httpCode + httpHint(result.httpCode);
    http.end();
    return result;
  }

  JsonDocument filter;
  filter["code"] = true;
  filter["msg"] = true;
  JsonObject item = filter["data"].add<JsonObject>();
  item["id"] = true;
  item["name"] = true;
  item["is_bind_hub"] = true;
  item["door_lock_relay_status"] = true;
  DeserializationError err =
      deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();

  if (err) {
    result.message = String("could not parse door list: ") + err.c_str();
    return result;
  }
  if (!payloadSucceeded(doc, result.message)) return result;
  if (!doc["data"].is<JsonArray>()) {
    result.message = "door list response had no data array";
    return result;
  }

  result.ok = true;
  return result;
}

static UnifiCallResult unifiGetDoorLockRuleOnce(const char *doorId, UnifiLockRule &out) {
  UnifiCallResult result;
  out = UnifiLockRule();
  if (!doorId || !*doorId) {
    result.message = "door has no id";
    return result;
  }

  String base = unifiBaseUrl();
  if (base.length() == 0) {
    result.message = "controller host not configured";
    return result;
  }

  String url = base + "/doors/" + doorId + "/lock_rule";
  NetworkClientSecure client;
  configureTls(client);

  HTTPClient http;
  http.setTimeout(UNIFI_HTTP_TIMEOUT_MS);
  http.setConnectTimeout(UNIFI_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) {
    result.message = "could not open connection to " + url;
    return result;
  }
  http.addHeader("Authorization", String("Bearer ") + configGet(PARAM_UNIFI_API_KEY));
  http.addHeader("Accept", "application/json");

  // Not logged on success: a lockdown re-reads every door's rule every
  // LOCKDOWN_SUPERVISE_MS, which would otherwise roll the log over in hours.
  result.httpCode = http.GET();
  // getString() de-chunks, unlike the raw getStream() used for the lists.
  String response = http.getString();
  http.end();

  if (result.httpCode != 200) {
    result.message = String("GET /doors/") + doorId + "/lock_rule returned HTTP " +
                     result.httpCode + httpHint(result.httpCode);
    return result;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, response);
  if (err) {
    result.message = String("could not parse lock rule: ") + err.c_str();
    return result;
  }
  if (!payloadSucceeded(doc, result.message)) return result;

  // An idle door's response shape is undocumented; anything without a type is
  // treated as "no rule, no active window".
  out.type = doc["data"]["type"] | "";
  out.endedTime = doc["data"]["ended_time"].as<uint32_t>();
  result.ok = true;
  return result;
}

static UnifiCallResult unifiGetDoorRelayUnlockedOnce(const char *doorId, bool &unlocked) {
  UnifiCallResult result;
  unlocked = false;
  if (!doorId || !*doorId) {
    result.message = "door has no id";
    return result;
  }

  String base = unifiBaseUrl();
  if (base.length() == 0) {
    result.message = "controller host not configured";
    return result;
  }

  String url = base + "/doors/" + doorId;
  NetworkClientSecure client;
  configureTls(client);

  HTTPClient http;
  http.setTimeout(UNIFI_HTTP_TIMEOUT_MS);
  http.setConnectTimeout(UNIFI_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) {
    result.message = "could not open connection to " + url;
    return result;
  }
  http.addHeader("Authorization", String("Bearer ") + configGet(PARAM_UNIFI_API_KEY));
  http.addHeader("Accept", "application/json");

  // Not logged on success, for the same reason as unifiGetDoorLockRule.
  result.httpCode = http.GET();
  String response = http.getString();
  http.end();

  if (result.httpCode != 200) {
    result.message = String("GET /doors/") + doorId + " returned HTTP " + result.httpCode +
                     httpHint(result.httpCode);
    return result;
  }

  JsonDocument filter;
  filter["code"] = true;
  filter["msg"] = true;
  filter["data"]["door_lock_relay_status"] = true;
  JsonDocument doc;
  DeserializationError err =
      deserializeJson(doc, response, DeserializationOption::Filter(filter));
  if (err) {
    result.message = String("could not parse door: ") + err.c_str();
    return result;
  }
  if (!payloadSucceeded(doc, result.message)) return result;
  const char *relay = doc["data"]["door_lock_relay_status"] | "";
  if (strcmp(relay, "lock") != 0 && strcmp(relay, "unlock") != 0) {
    result.message = String("door reported relay status '") + relay + "'";
    return result;
  }
  unlocked = strcmp(relay, "unlock") == 0;
  result.ok = true;
  return result;
}

static UnifiCallResult unifiSetDoorLockRuleOnce(const char *doorId, const char *ruleType,
                                                uint32_t intervalMinutes) {
  UnifiCallResult result;
  if (!doorId || !*doorId) {
    result.message = "door has no id";
    return result;
  }

  String base = unifiBaseUrl();
  if (base.length() == 0) {
    result.message = "controller host not configured";
    return result;
  }

  String url = base + "/doors/" + doorId + "/lock_rule";
  NetworkClientSecure client;
  configureTls(client);

  HTTPClient http;
  http.setTimeout(UNIFI_HTTP_TIMEOUT_MS);
  http.setConnectTimeout(UNIFI_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) {
    result.message = "could not open connection to " + url;
    return result;
  }
  http.addHeader("Authorization", String("Bearer ") + configGet(PARAM_UNIFI_API_KEY));
  http.addHeader("Accept", "application/json");
  http.addHeader("Content-Type", "application/json");

  JsonDocument bodyDoc;
  bodyDoc["type"] = ruleType;
  bool withInterval = intervalMinutes && strcmp(ruleType, "custom") == 0;
  if (withInterval) bodyDoc["interval"] = intervalMinutes;
  String body;
  serializeJson(bodyDoc, body);

  if (withInterval) {
    LOGD(kTag, "PUT /doors/%s/lock_rule type=%s interval=%lu", doorId, ruleType,
         static_cast<unsigned long>(intervalMinutes));
  } else {
    LOGD(kTag, "PUT /doors/%s/lock_rule type=%s", doorId, ruleType);
  }
  result.httpCode = http.PUT(body);
  String response = http.getString();
  http.end();

  if (result.httpCode != 200) {
    result.message = String("PUT /doors/") + doorId + "/lock_rule " + ruleType +
                     " returned HTTP " + result.httpCode + httpHint(result.httpCode);
    return result;
  }

  JsonDocument respDoc;
  if (deserializeJson(respDoc, response) == DeserializationError::Ok) {
    if (!payloadSucceeded(respDoc, result.message)) return result;
  }

  result.ok = true;
  return result;
}

static UnifiCallResult unifiPutPolicyResourcesOnce(JsonObjectConst policy, JsonArrayConst resources) {
  UnifiCallResult result;
  const char *id = policy["id"] | "";
  if (strlen(id) == 0) {
    result.message = "policy object has no id";
    return result;
  }

  String base = unifiBaseUrl();
  if (base.length() == 0) {
    result.message = "controller host not configured";
    return result;
  }

  JsonDocument bodyDoc;
  bodyDoc["name"] = policy["name"] | "";
  if (!policy["schedule_id"].isNull()) bodyDoc["schedule_id"] = policy["schedule_id"];
  // The write body's field is "resource" (singular) - the API reference names
  // it that way even though the GET response returns "resources" (plural).
  // Sending "resources" is silently ignored: the policy is stored with no
  // resources and the call still returns SUCCESS. That drops the doors from
  // every restored policy while looking like it worked. Verified on a live
  // UDM-Pro (2026-09): "resource" persists, "resources" clears. The reference
  // (§5.3) says an omitted field leaves the policy unchanged, which is not what
  // happened, so the full array is always sent. scripts/restore-policies.sh
  // reads its writes back for the same reason.
  JsonArray outResources = bodyDoc["resource"].to<JsonArray>();
  for (JsonVariantConst item : resources) outResources.add(item);

  String body;
  serializeJson(bodyDoc, body);

  String url = base + "/access_policies/" + id;
  NetworkClientSecure client;
  configureTls(client);

  HTTPClient http;
  http.setTimeout(UNIFI_HTTP_TIMEOUT_MS);
  http.setConnectTimeout(UNIFI_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) {
    result.message = "could not open connection to " + url;
    return result;
  }
  http.addHeader("Authorization", String("Bearer ") + configGet(PARAM_UNIFI_API_KEY));
  http.addHeader("Accept", "application/json");
  http.addHeader("Content-Type", "application/json");

  LOGD(kTag, "PUT /access_policies/%s with %u resources", id, outResources.size());
  result.httpCode = http.PUT(body);
  String response = http.getString();
  http.end();

  if (result.httpCode != 200) {
    result.message = String("PUT /access_policies/") + id + " returned HTTP " + result.httpCode +
                     httpHint(result.httpCode);
    return result;
  }

  JsonDocument respDoc;
  if (deserializeJson(respDoc, response) == DeserializationError::Ok) {
    if (!payloadSucceeded(respDoc, result.message)) return result;
  }

  result.ok = true;
  return result;
}

// A call that never connected (HTTP -1: no socket, refused, or a TLS handshake
// that could not get memory) is retried twice after a short random pause.
// Nothing reached the controller, so a retried PUT is never applied twice.
// Door workers starting together had every handshake fail at once on the live
// device (2026-10-31); the random pause spreads them out.
template <typename Call>
UnifiCallResult withConnectRetry(Call call) {
  UnifiCallResult r = call();
  for (int i = 0; i < 2 && !r.ok && r.httpCode == HTTPC_ERROR_CONNECTION_REFUSED; i++) {
    vTaskDelay(pdMS_TO_TICKS(150 + esp_random() % 350));
    r = call();
  }
  return r;
}

UnifiCallResult unifiFetchPolicies(JsonDocument &doc) {
  return withConnectRetry([&] { return unifiFetchPoliciesOnce(doc); });
}

UnifiCallResult unifiFetchDoors(JsonDocument &doc) {
  return withConnectRetry([&] { return unifiFetchDoorsOnce(doc); });
}

UnifiCallResult unifiGetDoorLockRule(const char *doorId, UnifiLockRule &out) {
  return withConnectRetry([&] { return unifiGetDoorLockRuleOnce(doorId, out); });
}

UnifiCallResult unifiGetDoorRelayUnlocked(const char *doorId, bool &unlocked) {
  return withConnectRetry([&] { return unifiGetDoorRelayUnlockedOnce(doorId, unlocked); });
}

UnifiCallResult unifiSetDoorLockRule(const char *doorId, const char *ruleType,
                                     uint32_t intervalMinutes) {
  return withConnectRetry(
      [&] { return unifiSetDoorLockRuleOnce(doorId, ruleType, intervalMinutes); });
}

UnifiCallResult unifiPutPolicyResources(JsonObjectConst policy, JsonArrayConst resources) {
  return withConnectRetry([&] { return unifiPutPolicyResourcesOnce(policy, resources); });
}
