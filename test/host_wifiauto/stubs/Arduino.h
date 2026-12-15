#pragma once
// Minimale Arduino-schim voor de host-test van WifiAuto.cpp.
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
extern unsigned long g_millis;
inline unsigned long millis() { return g_millis; }
struct SerialShim {
  void printf(const char* f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); }
  void println(const char* s) { puts(s); }
};
extern SerialShim Serial;

#include <string>
// Een minimale Arduino-String (alleen wat de te testen bestanden gebruiken).
class String {
 public:
  std::string s;
  String() {} String(const char* c) : s(c ? c : "") {} String(const std::string& x) : s(x) {}
  int indexOf(const char* t) const { size_t p = s.find(t); return p == std::string::npos ? -1 : (int)p; }
  int indexOf(char c, int from = 0) const { size_t p = s.find(c, (size_t)from); return p == std::string::npos ? -1 : (int)p; }
  String substring(int a, int b = -1) const { return String(b < 0 ? s.substr((size_t)a) : s.substr((size_t)a, (size_t)(b - a))); }
  long toInt() const { return atol(s.c_str()); }
  size_t length() const { return s.size(); }
  const char* c_str() const { return s.c_str(); }
  char operator[](size_t i) const { return s[i]; }
  bool operator==(const char* c) const { return s == c; }
  bool operator!=(const char* c) const { return s != c; }
  void trim() { size_t a = s.find_first_not_of(" \t\r\n"); size_t b = s.find_last_not_of(" \t\r\n"); s = (a == std::string::npos) ? "" : s.substr(a, b - a + 1); }
};
