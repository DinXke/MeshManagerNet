#pragma once
// Schim van MyMesh voor de host-test van PowerWatch.cpp: alleen wat PowerWatch gebruikt.
#include <stdint.h>
#include <stddef.h>
class MyMesh {
 public:
  int dm_calls = 0, ch_calls = 0; bool dm_ok = true, ch_ok = true;
  bool ohSendAlert(const uint8_t*, int, const char*) { dm_calls++; return dm_ok; }
  bool sendChannelText(const uint8_t*, int, const char*, const char*) { ch_calls++; return ch_ok; }
  const char* getNodeName() { return "testnode"; }
};
