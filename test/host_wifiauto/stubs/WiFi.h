#pragma once
#include <Arduino.h>
#define WL_CONNECTED 3
#define WL_DISCONNECTED 6
struct IPAddress {
  uint32_t v = 0;
  operator uint32_t() const { return v; }
  bool fromString(const char* s) {                    // alleen "a.b.c.d"
    unsigned a, b, c, d; char x;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &x) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return false;
    v = a | (b << 8) | (c << 16) | ((uint32_t)d << 24);
    return true;
  }
};
extern int g_wifi_status;
struct WiFiShim {
  IPAddress gatewayIP() { IPAddress a; a.v = 0x0100A8C0; return a; }
  int status() { return g_wifi_status; }
};
extern WiFiShim WiFi;
