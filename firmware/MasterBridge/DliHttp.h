#ifndef DLI_HTTP_H
#define DLI_HTTP_H

#include <HTTPClient.h>
#include "Config.h"

// Human-readable HTTP result for log lines: library errors (timeouts,
// refused connections) come back as negative codes from HTTPClient.
String httpCodeStr(int code) {
  String out = "HTTP " + String(code);
  if (code < 0) out += " (" + HTTPClient::errorToString(code) + ")";
  else if (code == 401) out += " (auth rejected - check DLI_USER/DLI_PASS)";
  return out;
}

inline bool httpOk(int code) { return code >= 200 && code < 300; }

// Prepares a request to a Digital Loggers unit. "Connection: close" lets the
// strip's small embedded web server free the socket immediately instead of
// holding a keep-alive slot we never reuse.
bool dliBegin(HTTPClient& http, const String& ip, const String& path,
              uint16_t connectMs, uint16_t readMs) {
  http.setConnectTimeout(connectMs);
  http.setTimeout(readMs);
  http.setReuse(false);
  if (!http.begin("http://" + ip + path)) return false;
  http.setAuthorization(DLI_USER, DLI_PASS);
  return true;
}

String urlEncode(const String& s) {
  static const char hex[] = "0123456789ABCDEF";
  String out;
  out.reserve(s.length() * 3);
  for (unsigned int i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 0x0F];
    }
  }
  return out;
}

#endif
