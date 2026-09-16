#include "UnifiAccess.h"

#include <HTTPClient.h>
#include <NetworkClientSecure.h>

#include "Config.h"
#include "Logger.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "unifi";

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

}  // namespace

String unifiBaseUrl() {
  String host = configControllerHost();
  if (host.length() == 0) return String();
  return String("https://") + host + ":" + UNIFI_API_PORT + UNIFI_API_BASE_PATH;
}

UnifiCallResult unifiFetchPolicies(JsonDocument &doc) {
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
    result.message = String("GET /access_policies returned HTTP ") + result.httpCode;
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

UnifiCallResult unifiFetchDoors(JsonDocument &doc) {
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

  LOGD(kTag, "GET %s/doors", base.c_str());
  result.httpCode = http.GET();
  if (result.httpCode != 200) {
    result.message = String("GET /doors returned HTTP ") + result.httpCode;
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

UnifiCallResult unifiSetDoorLockRule(const char *doorId, const char *ruleType) {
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

  String body = String("{\"type\":\"") + ruleType + "\"}";
  LOGD(kTag, "PUT /doors/%s/lock_rule type=%s", doorId, ruleType);
  result.httpCode = http.PUT(body);
  String response = http.getString();
  http.end();

  if (result.httpCode != 200) {
    result.message =
        String("PUT /doors/") + doorId + "/lock_rule returned HTTP " + result.httpCode;
    return result;
  }

  JsonDocument respDoc;
  if (deserializeJson(respDoc, response) == DeserializationError::Ok) {
    if (!payloadSucceeded(respDoc, result.message)) return result;
  }

  result.ok = true;
  return result;
}

UnifiCallResult unifiPutPolicyResources(JsonObjectConst policy, JsonArrayConst resources) {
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
  // UDM-Pro (2026-09): "resource" persists, "resources" clears.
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
    result.message = String("PUT /access_policies/") + id + " returned HTTP " + result.httpCode;
    return result;
  }

  JsonDocument respDoc;
  if (deserializeJson(respDoc, response) == DeserializationError::Ok) {
    if (!payloadSucceeded(respDoc, result.message)) return result;
  }

  result.ok = true;
  return result;
}
