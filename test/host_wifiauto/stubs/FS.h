#pragma once
// Een bestandssysteem in het geheugen, met de aanroepen die WifiAuto.cpp gebruikt.
#include <Arduino.h>
#include <string>
#include <map>
namespace fs {
class File {
 public:
  std::string* data = nullptr; size_t pos = 0; bool wr = false; bool ok = false;
  explicit operator bool() const { return ok; }
  size_t size() const { return data ? data->size() : 0; }
  size_t read(uint8_t* b, size_t n) { size_t r = 0; while (r < n && data && pos < data->size()) b[r++] = (uint8_t)(*data)[pos++]; return r; }
  void print(const char* s) { if (wr && data) data->append(s); }
  void print(char c) { if (wr && data) data->push_back(c); }
  void printf(const char* f, ...) { char t[1024]; va_list a; va_start(a, f); vsnprintf(t, sizeof t, f, a); va_end(a); print(t); }
  String readString() { String r; while (data && pos < data->size()) r.s.push_back((*data)[pos++]); return r; }
  void close() {}
};
class FS {
 public:
  std::map<std::string, std::string> files;
  bool exists(const char* p) { return files.count(p) > 0; }
  File open(const char* p, const char* mode, bool = false) {
    File f; f.ok = true;
    if (mode[0] == 'w') { files[p] = ""; f.wr = true; f.data = &files[p]; }
    else { if (!files.count(p)) { f.ok = false; return f; } f.data = &files[p]; }
    return f;
  }
};
}
