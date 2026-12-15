#include "AlertLog.h"

#include <stdio.h>
#include <string.h>

struct AlogEntry {
  uint32_t id;
  uint32_t ms;
  uint32_t epoch;
  uint8_t  src;
  uint8_t  hersteld;
  uint8_t  via;
  char     naam[ALOG_NAME_MAX];
  char     tekst[ALOG_TEXT_MAX];
};

static AlogEntry   _ring[ALOG_MAX];
static uint8_t     _head = 0;          // volgende schrijfplaats
static uint8_t     _n = 0;             // gevulde plaatsen
static uint32_t    _total = 0;
static AlogClockFn _clock = nullptr;
static volatile bool _lock = false;    // schrijver (hoofdlus) en lezer (webserver) lopen op verschillende cores

static void lockTake() { while (__atomic_test_and_set(&_lock, __ATOMIC_ACQUIRE)) { } }
static void lockFree() { __atomic_clear(&_lock, __ATOMIC_RELEASE); }

void alog_set_clock(AlogClockFn fn) { _clock = fn; }

/* Een tekst in een vast veld, altijd afgesloten, en zonder stuurtekens: een
 * regeleinde in een melding heeft hier geen betekenis en maakt elke weergave
 * erna lastiger. Gewone en UTF-8-bytes blijven staan; het schermen voor JSON
 * gebeurt bij het uitschrijven. */
static void kopie(char* dst, size_t max, const char* src) {
  size_t o = 0;
  for (; src && *src && o + 1 < max; src++) {
    unsigned char c = (unsigned char)*src;
    dst[o++] = (c < 0x20) ? ' ' : (char)c;
  }
  dst[o] = 0;
}

void alog_add(uint8_t src, const char* naam, const char* tekst, bool hersteld,
              uint8_t via, uint32_t now_ms) {
  uint32_t epoch = _clock ? _clock() : 0;
  lockTake();
  AlogEntry& e = _ring[_head];
  e.id = ++_total;
  e.ms = now_ms;
  e.epoch = epoch;
  e.src = src > ALOG_NETUITVAL ? (uint8_t)ALOG_IPMON : src;
  e.hersteld = hersteld ? 1 : 0;
  e.via = via > ALOG_VIA_GEEN ? (uint8_t)ALOG_VIA_NIET : via;
  kopie(e.naam, sizeof(e.naam), naam);
  kopie(e.tekst, sizeof(e.tekst), tekst);
  _head = (uint8_t)((_head + 1) % ALOG_MAX);
  if (_n < ALOG_MAX) _n++;
  lockFree();
}

int alog_count() { return _n; }
uint32_t alog_total() { return _total; }

void alog_reset() {
  lockTake();
  _head = 0; _n = 0; _total = 0;
  memset(_ring, 0, sizeof(_ring));
  lockFree();
}

static const char* srcNaam(uint8_t s) {
  return s == ALOG_POWER ? "power" : s == ALOG_NETUITVAL ? "netuitval" : "ipmon";
}
static const char* viaNaam(uint8_t v) {
  switch (v) {
    case ALOG_VIA_DM: return "dm";
    case ALOG_VIA_KANAAL: return "kanaal";
    case ALOG_VIA_BEIDE: return "beide";
    case ALOG_VIA_GEEN: return "geen";
    default: return "niet";
  }
}

size_t alog_rows_json(char* out, size_t max, int limit, AlogEscFn esc, uint32_t now_ms,
                      int* written, bool* truncated) {
  if (written) *written = 0;
  if (truncated) *truncated = false;
  if (out == nullptr || max == 0 || esc == nullptr) return 0;
  out[0] = 0;
  size_t p = 0;
  int w = 0;
  bool trunc = false;
  char en[ALOG_NAME_MAX * 2 + 4], et[ALOG_TEXT_MAX * 2 + 4];

  lockTake();
  int n = _n < limit ? _n : limit;
  for (int k = 0; k < n; k++) {
    const AlogEntry& e = _ring[(_head + ALOG_MAX - 1 - k) % ALOG_MAX];   // nieuwste eerst
    esc(en, sizeof(en), e.naam);
    esc(et, sizeof(et), e.tekst);
    uint32_t age = (uint32_t)(now_ms - e.ms) / 1000UL;
    int r = snprintf(out + p, max - p,
      "%s{\"id\":%lu,\"age\":%lu,\"t\":%lu,\"src\":\"%s\",\"n\":\"%s\",\"tx\":\"%s\",\"ok\":%u,\"via\":\"%s\"}",
      w ? "," : "", (unsigned long)e.id, (unsigned long)age, (unsigned long)e.epoch,
      srcNaam(e.src), en, et, (unsigned)e.hersteld, viaNaam(e.via));
    if (r < 0 || (size_t)r >= max - p) {      // past niet meer: dit element laten we weg, niet half
      out[p] = 0;
      trunc = true;
      break;
    }
    p += (size_t)r;
    w++;
  }
  lockFree();
  if (written) *written = w;
  if (truncated) *truncated = trunc;
  return p;
}

size_t alog_json(char* out, size_t max, AlogEscFn esc, uint32_t now_ms) {
  /* De rijen worden eerst op een vaste plek (na 60 tekens ruimte voor de kop)
   * geschreven, omdat pas daarna bekend is hoeveel er pasten; daarna schuift de
   * kop ervoor. Zo staat het aantal in de kop en is de JSON nooit half. */
  const size_t KOP = 60, STAART = 4;
  if (out == nullptr || esc == nullptr || max < KOP + STAART + 2) return 0;
  int w = 0; bool tr = false;
  size_t rl = alog_rows_json(out + KOP, max - KOP - STAART, ALOG_MAX, esc, now_ms, &w, &tr);
  char kop[KOP];
  int hl = snprintf(kop, sizeof(kop), "{\"n\":%d,\"max\":%d,\"trunc\":%d,\"alerts\":[", w, ALOG_MAX, tr ? 1 : 0);
  if (hl <= 0 || (size_t)hl >= KOP) return 0;
  memmove(out + hl, out + KOP, rl);
  memcpy(out, kop, (size_t)hl);
  size_t p = (size_t)hl + rl;
  out[p++] = ']'; out[p++] = '}'; out[p] = 0;
  return p;
}
