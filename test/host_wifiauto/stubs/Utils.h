#pragma once
#include <stdint.h>
#include <stddef.h>
namespace mesh { struct Utils { static void sha256(uint8_t* h, size_t n, const uint8_t*, int) { for (size_t i = 0; i < n; i++) h[i] = (uint8_t)i; } }; }
