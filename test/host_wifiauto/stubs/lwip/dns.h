#pragma once
#include <stdint.h>
typedef int err_t;
#define ERR_OK 0
#define ERR_INPROGRESS -5
struct ip4_addr_t { uint32_t addr; };
struct ip_addr_t { ip4_addr_t ip4; };
#define IP_IS_V4(a) 1
#define ip_2_ip4(a) (&(a)->ip4)
#define ip4_addr_get_u32(a) ((a)->addr)
typedef void (*dns_found_callback)(const char*, const ip_addr_t*, void*);
// Bestuurbaar vanuit de test: 0 = meteen gevonden (ERR_OK), 1 = onderweg (ERR_INPROGRESS, callback bewaard), 2 = mislukt
extern int g_dns_mode;
extern dns_found_callback g_dns_cb;
extern void* g_dns_arg;
extern uint32_t g_dns_addr;
inline err_t dns_gethostbyname(const char*, ip_addr_t* a, dns_found_callback cb, void* arg) {
  if (g_dns_mode == 0) { a->ip4.addr = g_dns_addr; return ERR_OK; }
  if (g_dns_mode == 1) { g_dns_cb = cb; g_dns_arg = arg; return ERR_INPROGRESS; }
  return -1;
}
