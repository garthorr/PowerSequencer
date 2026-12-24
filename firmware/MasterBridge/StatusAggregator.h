#ifndef STATUS_AGGREGATOR_H
#define STATUS_AGGREGATOR_H
#include <math.h>
#include <ArduinoJson.h>
#include "Types.h"
#include "Config.h"
#include "DiagLog.h"
#include "DliHttp.h"

// Searches a JSON response for a current reading: a bare number, a known
// key ("value", "amps", ...), or a nested meter whose key mentions current
// (e.g. DLI meter values like {"buses.0.current": {"value": 1.2}}).
bool amperageFromJson(JsonVariantConst v, float& out, int depth) {
  if (depth > 3) return false;
  if (v.is<float>()) {
    float f = v.as<float>();
    if (!isfinite(f)) return false;
    out = f;
    return true;
  }
  if (v.is<JsonObjectConst>()) {
    JsonObjectConst obj = v.as<JsonObjectConst>();
    static const char* const keys[] = {"value", "amps", "current", "reading"};
    for (const char* k : keys) {
      JsonVariantConst m = obj[k];
      if (m.is<float>() && isfinite(m.as<float>())) { out = m.as<float>(); return true; }
    }
    for (JsonPairConst kv : obj) {
      String key = kv.key().c_str();
      key.toLowerCase();
      if (key.indexOf("current") >= 0 || key == "amps" || key.indexOf("ampere") >= 0) {
        if (amperageFromJson(kv.value(), out, depth + 1)) return true;
      }
    }
    return false;
  }
  if (v.is<JsonArrayConst>()) {
    JsonArrayConst arr = v.as<JsonArrayConst>();
    if (arr.size() > 0) return amperageFromJson(arr[0], out, depth + 1);
  }
  return false;
}

// True only if the payload actually contains a number. An endpoint that
// answers 200 with something else (an HTML page, a status object) must not
// be locked in as the current sensor, or the rack would read 0 A forever.
bool extractAmps(const String& raw, float& out) {
  String payload = raw;
  payload.trim();
  if (payload.length() == 0) return false;

  const char* start = payload.c_str();
  char* end = nullptr;
  float val = strtof(start, &end);
  if (end != start) {
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end == '\0') {
      if (!isfinite(val)) return false;
      out = val;
      return true;
    }
  }

  DynamicJsonDocument doc(4096);
  if (deserializeJson(doc, payload)) return false;
  return amperageFromJson(doc.as<JsonVariantConst>(), out, 0);
}

const char* const AMPS_ENDPOINTS[] = {
  "/restapi/meter/values/", "/restapi/relay/amps/", "/restapi/relay/current/",
  "/restapi/relay/status/", "/amps"
};

// Records a failed poll. A strip that was online is only declared OFFLINE
// after OFFLINE_AFTER_FAILURES consecutive failures, so one slow response
// (ARP refresh, busy embedded web server) doesn't flap the status.
void recordPollFailure(PowerStrip& s, const String& reason) {
  String prevError = s.lastError;
  s.lastError = reason;
  if (s.failCount < 255) s.failCount++;

  if (s.online) {
    if (s.failCount >= OFFLINE_AFTER_FAILURES) {
      s.online = false;
      DiagLog.log("Rack '" + s.name + "' (" + s.ip + ") OFFLINE after " +
                  String(s.failCount) + " failed polls: " + reason);
    } else if (s.failCount == 1) {
      DiagLog.log("Rack '" + s.name + "' poll failed, retrying: " + reason);
    }
  } else if (reason != prevError) {
    DiagLog.log("Rack '" + s.name + "' (" + s.ip + ") unreachable: " + reason);
  }
}

void pollAmps(PowerStrip& s) {
  HTTPClient http;

  if (s.workingEndpoint.length() > 0) {
    int code = -1;
    String payload;
    if (dliBegin(http, s.ip, s.workingEndpoint, POLL_CONNECT_TIMEOUT_MS, POLL_READ_TIMEOUT_MS)) {
      code = http.GET();
      if (code == 200) payload = http.getString();
      http.end();
    }
    float val;
    if (code == 200 && extractAmps(payload, val)) {
      s.amps = val;
      s.ampsValid = true;
      s.ampsDebug = s.workingEndpoint + " -> \"" + payloadSnippet(payload) + "\" = " + String(val, 2) + " A";
      return;
    }
    DiagLog.log("Rack '" + s.name + "' current sensor " + s.workingEndpoint + " stopped working (" +
                (code == 200 ? String("no number in \"") + payloadSnippet(payload) + "\"" : httpCodeStr(code)) +
                "), searching again");
    s.workingEndpoint = "";
    s.nextAmpsProbeMs = 0;
  }

  // No known endpoint: probe, but not on every poll. Probing hits up to five
  // URLs, which would slow polling of every rack and load the strip.
  if (s.nextAmpsProbeMs != 0 && (int32_t)(millis() - s.nextAmpsProbeMs) < 0) return;

  String probeResults;
  for (const char* ep : AMPS_ENDPOINTS) {
    int code = -1;
    String payload;
    if (dliBegin(http, s.ip, ep, POLL_CONNECT_TIMEOUT_MS, POLL_READ_TIMEOUT_MS)) {
      code = http.GET();
      if (code == 200) payload = http.getString();
      http.end();
    }
    float val;
    if (code == 200 && extractAmps(payload, val)) {
      s.amps = val;
      s.ampsValid = true;
      s.workingEndpoint = ep;
      s.ampsDebug = String(ep) + " -> \"" + payloadSnippet(payload) + "\" = " + String(val, 2) + " A";
      DiagLog.log("Rack '" + s.name + "' current sensor found: " + s.ampsDebug);
      return;
    }
    probeResults += String(ep) + " -> " +
                    (code == 200 ? String("200 but no number: \"") + payloadSnippet(payload, 40) + "\""
                                 : httpCodeStr(code)) + "; ";
  }

  s.amps = 0;
  s.ampsValid = false;
  s.ampsDebug = "no current sensor found (retrying every " + String(AMPS_REPROBE_MS / 1000) + "s)";
  s.nextAmpsProbeMs = (millis() + AMPS_REPROBE_MS) | 1;  // never 0 ("probe now")
  if (!s.ampsProbeLogged) {
    DiagLog.log("Rack '" + s.name + "' no current sensor found: " + probeResults);
    s.ampsProbeLogged = true;
  }
}

// Polls one strip. Runs on the network task against a private copy, so it
// may block on HTTP without holding any lock.
void pollStrip(PowerStrip& s, bool networkUp) {
  s.everPolled = true;

  if (!networkUp) {
    recordPollFailure(s, "bridge has no network link");
    return;
  }

  HTTPClient http;
  int code = -1;
  String payload;
  if (!dliBegin(http, s.ip, "/restapi/relay/outlets/", POLL_CONNECT_TIMEOUT_MS, POLL_READ_TIMEOUT_MS)) {
    recordPollFailure(s, "invalid address '" + s.ip + "'");
    return;
  }
  code = http.GET();
  if (code == 200) payload = http.getString();
  http.end();

  if (code != 200) {
    recordPollFailure(s, "outlet list " + httpCodeStr(code));
    return;
  }

  // Keep only the fields we use: DLI outlet objects carry several more,
  // which could otherwise exhaust a fixed-size document.
  StaticJsonDocument<64> filter;
  filter[0]["name"] = true;
  filter[0]["state"] = true;
  DynamicJsonDocument doc(3072);
  DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter));
  if (err || !doc.is<JsonArray>()) {
    recordPollFailure(s, String("outlet list unreadable (") + (err ? err.c_str() : "not a list") +
                         "): \"" + payloadSnippet(payload) + "\"");
    return;
  }

  JsonArray arr = doc.as<JsonArray>();
  bool anyOn = false, anyOff = false;
  uint8_t n = 0;
  for (JsonVariant o : arr) {
    if (n >= MAX_OUTLETS) break;
    const char* name = o["name"] | "";
    s.outlets[n].name = strlen(name) ? String(name) : "Outlet " + String(n + 1);
    s.outlets[n].state = o["state"] | false;
    if (s.outlets[n].state) anyOn = true; else anyOff = true;
    n++;
  }
  s.outletCount = n;
  s.state = (anyOn && anyOff) ? StripState::Mixed
          : anyOn             ? StripState::On
          : anyOff            ? StripState::Off
                              : StripState::Unknown;

  if (!s.online) {
    DiagLog.log("Rack '" + s.name + "' (" + s.ip + ") ONLINE, " + String(n) + " outlets");
    s.ampsProbeLogged = false;
    s.nextAmpsProbeMs = 0;
  } else if (s.failCount > 0) {
    DiagLog.log("Rack '" + s.name + "' recovered after " + String(s.failCount) + " failed poll(s)");
  }
  s.online = true;
  s.failCount = 0;
  s.lastError = "";

  pollAmps(s);
}
#endif
