#pragma once
#include <stdint.h>
#include <stddef.h>
#define IP_PROTO_ICMP 1
#define ICMP_ECHO 8
#define ICMP_ER 0
struct icmp_echo_hdr { uint8_t type, code; uint16_t chksum, id, seqno; };
struct ip_hdr { uint8_t vhl; };
#define ICMPH_TYPE_SET(h,t) ((h)->type=(t))
#define ICMPH_CODE_SET(h,c) ((h)->code=(c))
#define ICMPH_TYPE(h) ((h)->type)
#define IPH_HL(h) ((h)->vhl & 15)
uint16_t inet_chksum(const void*, uint16_t);
