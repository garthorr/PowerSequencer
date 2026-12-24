#ifndef SEQUENCE_ENGINE_H
#define SEQUENCE_ENGINE_H
#include "Types.h"
#include "Config.h"
#include "DiagLog.h"
#include "DliHttp.h"

// Switches every outlet of a strip on or off via the DLI "outlet?a=" command.
// Some DLI firmware answers with a redirect to its status page, so any
// 2xx/3xx counts as accepted. Retries once, since a dropped ON command means
// equipment silently stays dark.
bool sendBatchCommand(const String& rackName, const String& ip, bool turnOn, bool allowRetry) {
  const char* command = turnOn ? "ON" : "OFF";
  int code = -1;
  for (int attempt = 0; attempt < (allowRetry ? 2 : 1); attempt++) {
    if (attempt > 0) vTaskDelay(pdMS_TO_TICKS(300));
    HTTPClient http;
    if (!dliBegin(http, ip, String("/outlet?a=") + command, CMD_CONNECT_TIMEOUT_MS, CMD_READ_TIMEOUT_MS)) {
      DiagLog.log("Command " + String(command) + " to '" + rackName + "' FAILED: invalid address '" + ip + "'");
      return false;
    }
    code = http.GET();
    http.end();
    if (code >= 200 && code < 400) {
      if (attempt > 0) DiagLog.log("Command " + String(command) + " to '" + rackName + "' succeeded on retry");
      return true;
    }
  }
  DiagLog.log("Command " + String(command) + " to '" + rackName + "' (" + ip + ") FAILED: " + httpCodeStr(code));
  return false;
}

// DLI REST writes need a form-encoded "value" and the X-CSRF header; without
// the header the strip rejects the request as a possible CSRF attempt.
bool renameOutlet(const String& rackName, const String& ip, uint8_t outlet, const String& newName) {
  HTTPClient http;
  String path = "/restapi/relay/outlets/" + String(outlet) + "/name/";
  if (!dliBegin(http, ip, path, CMD_CONNECT_TIMEOUT_MS, CMD_READ_TIMEOUT_MS)) return false;
  http.addHeader("X-CSRF", "x");
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  int code = http.PUT("value=" + urlEncode(newName));
  http.end();
  if (httpOk(code)) {
    DiagLog.log("Rack '" + rackName + "' outlet " + String(outlet + 1) + " renamed to '" + newName + "'");
    return true;
  }
  DiagLog.log("Rename of '" + rackName + "' outlet " + String(outlet + 1) + " FAILED: " + httpCodeStr(code));
  return false;
}
#endif
