#pragma once
#include <stdint.h>
#include <lwip/dns.h>
typedef void (*tcpip_callback_fn)(void*);
extern int g_tcpip_fail;
// De tcpip-thread nagebootst: de callback loopt meteen (of de wachtrij zit 'vol').
inline int tcpip_try_callback(tcpip_callback_fn f, void* arg) { if (g_tcpip_fail) return -1; f(arg); return 0; }
