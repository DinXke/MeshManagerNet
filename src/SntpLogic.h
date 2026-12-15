#pragma once

#include <stdint.h>
#include <stddef.h>

/* ============================================================================
 * SntpLogic -- het pakket, de controle van het antwoord en het SCHEMA van de
 * NTP-client, zonder een enkele hardware-aanroep.
 *
 * WAAROM EEN EIGEN SNTP EN NIET esp_sntp/configTime(). Die zetten de systeemtijd
 * in BEIDE richtingen. Onze adverts dragen deze klok en een klok die terug gaat
 * maakt de repeater onzichtbaar (zie ClockRule.h). Wat hier staat levert alleen
 * een tijd af; of die gebruikt wordt, beslist clkDecide() -- dezelfde regel als
 * voor de site-tijd. Een time-out, een slecht antwoord, een antwoord van de
 * verkeerde afzender: allemaal 'geen uitslag', en NOOIT een klok zetten.
 *
 * Alles hier is stdint-only en draait ook op de pc (test/host_wifiauto/).
 * ==========================================================================*/

// ----------------------------------------------------------------- het pakket

#define SNTP_LEN        48
#define SNTP_PORT       123
/* Seconden tussen 1900 (NTP) en 1970 (UNIX). */
#define NTP_UNIX_DELTA  2208988800UL
/* 2^32 - 2208988800: wat er bij de NTP-seconden moet als de teller na 7 feb 2036
 * is rondgeslagen (era 1). */
#define NTP_ERA1_ADD    2085978496UL

/* Een vraag: LI=0, versie 4, modus 3 (client). Het enige dat we invullen is het
 * zendtijdstip (bytes 40..47): een willekeurige waarde die de server in zijn
 * antwoord terugzet als 'originate' (bytes 24..31). Alleen een antwoord dat dat
 * teruggeeft is een antwoord op ONZE vraag; zo kan niemand een tijd in onze klok
 * schuiven door blind pakketjes naar onze poort te sturen. */
inline void sntpBuild(uint8_t* p, uint32_t orig_hi, uint32_t orig_lo) {
  for (int i = 0; i < SNTP_LEN; i++) p[i] = 0;
  p[0] = (uint8_t)((0 << 6) | (4 << 3) | 3);
  p[40] = (uint8_t)(orig_hi >> 24); p[41] = (uint8_t)(orig_hi >> 16); p[42] = (uint8_t)(orig_hi >> 8); p[43] = (uint8_t)orig_hi;
  p[44] = (uint8_t)(orig_lo >> 24); p[45] = (uint8_t)(orig_lo >> 16); p[46] = (uint8_t)(orig_lo >> 8); p[47] = (uint8_t)orig_lo;
}

/* NTP-seconden -> UNIX-seconden, met de era-overloop van 2036. Een NTP-teller met
 * het hoge bit aan is era 0 (1968..2036); met het bit uit is het era 1 (2036..2104).
 * De waarden tussen 1968 en 1970 (hoge bit aan, onder 2208988800) bestaan niet als
 * echte tijd en landen via de era-1-tak ver na 2100 -- buiten het venster van
 * ClockRule.h, dus afgewezen. */
inline uint32_t sntpToUnix(uint32_t ntp_sec) {
  if (ntp_sec >= NTP_UNIX_DELTA) return ntp_sec - (uint32_t)NTP_UNIX_DELTA;
  return ntp_sec + (uint32_t)NTP_ERA1_ADD;
}

enum SntpRes {
  SNTP_OK = 0,
  SNTP_KORT,      // minder dan 48 bytes (afgekapt)
  SNTP_MODE,      // geen serverantwoord (modus 4)
  SNTP_VERSIE,    // versie 3 of 4 verwacht
  SNTP_LI,        // leap-indicator 3: de server is niet gesynchroniseerd
  SNTP_KOD,       // stratum 0: kiss-of-death ("RATE", "DENY", ...): laat het met rust
  SNTP_STRATUM,   // stratum 16 of hoger: onsynchroon
  SNTP_ORIGIN,    // het antwoord herhaalt onze vraag niet: niet het antwoord op ONZE vraag
  SNTP_NUL,       // zendtijdstip nul: geen tijd
  SNTP_BRON       // afzender is niet de server die we vroegen: negeren, niet als fout tellen
};

inline uint32_t sntpBE(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Controleert een antwoord en levert de UNIX-tijd (hele seconden, afgerond NAAR
 * BENEDEN: liever een seconde achter dan voor, want 'voor' is de enige foute
 * kant). `src_ip`/`want_ip` zijn de afzender en de gevraagde server in
 * netwerkvolgorde zoals de aanroeper ze heeft; ze hoeven alleen gelijk te zijn. */
inline SntpRes sntpParse(const uint8_t* p, size_t len, uint32_t src_ip, uint32_t want_ip,
                         uint32_t orig_hi, uint32_t orig_lo, uint32_t* unix_out) {
  if (src_ip != want_ip) return SNTP_BRON;
  if (p == 0 || len < SNTP_LEN) return SNTP_KORT;
  unsigned li = p[0] >> 6, vn = (p[0] >> 3) & 7, mode = p[0] & 7;
  if (mode != 4) return SNTP_MODE;
  if (vn != 3 && vn != 4) return SNTP_VERSIE;
  if (li == 3) return SNTP_LI;
  if (p[1] == 0) return SNTP_KOD;
  if (p[1] >= 16) return SNTP_STRATUM;
  if (sntpBE(p + 24) != orig_hi || sntpBE(p + 28) != orig_lo) return SNTP_ORIGIN;
  uint32_t tx_sec = sntpBE(p + 40), tx_frac = sntpBE(p + 44);
  if (tx_sec == 0 && tx_frac == 0) return SNTP_NUL;
  if (unix_out) *unix_out = sntpToUnix(tx_sec);
  return SNTP_OK;
}

// ------------------------------------------------------------------ het schema

#define NTP_SETTLE_MS        5000UL            // na een verbinding eerst even tot rust (zoals IPM_SETTLE_MS)
#define NTP_CONNECT_GAP_MS   (10UL * 60000UL)  // een verbinding binnen 10 min na een gelukte meting vraagt niet opnieuw
#define NTP_FAILS_MAX        4                 // pogingen per reeks: 1 direct + wachten 1, 5, 30 min
#define NTP_IV_MAX_H         168
static const uint32_t NTP_RETRY_WAIT_MS[NTP_FAILS_MAX - 1] = { 1UL * 60000UL, 5UL * 60000UL, 30UL * 60000UL };

struct NtpCfg {
  bool     on;
  uint16_t iv_h;      // 0 = alleen na het verbinden, 1..168 uur
  bool     gw;        // de gateway als tweede server
};

struct NtpSched {
  bool     up_prev;       // wifi was de vorige keer verbonden
  uint32_t settle_until;
  bool     need_connect;  // er is verbonden en er is nog geen geslaagde meting sindsdien
  bool     manual;        // 'ntp nu'
  bool     has_next;
  uint32_t next_periodic;
  bool     has_retry;
  uint32_t retry_at;
  uint8_t  fails;         // mislukte pogingen in deze reeks
  bool     had_ok;
  uint32_t last_ok;
  bool     busy;          // er loopt een poging
};

inline void ntpSchedReset(NtpSched* s) {
  s->up_prev = false; s->settle_until = 0; s->need_connect = false; s->manual = false;
  s->has_next = false; s->next_periodic = 0; s->has_retry = false; s->retry_at = 0;
  s->fails = 0; s->had_ok = false; s->last_ok = 0; s->busy = false;
}

enum NtpAct { NTP_NONE = 0, NTP_START = 1, NTP_ABORT = 2 };

inline bool ntpPassed(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

/* Eenmaal per ronde. START = begin nu een poging (de aanroeper zet daarna
 * busy, zie hieronder: dat doet deze functie zelf). ABORT = een lopende poging
 * stoppen omdat wifi weg is of de client uit staat; dat is GEEN mislukking.
 *
 * `inert`: de veilige modus. Niets doen.
 *
 * WIFI-UIT-MODUS (netuitval). Deze client draait alleen als wifi toch aan staat
 * en houdt hem nooit aan of open: valt wifi weg midden in een poging, dan is dat
 * een ABORT zonder teller, en de volgende verbinding begint opnieuw. */
inline NtpAct ntpSchedStep(const NtpCfg& c, NtpSched& s, uint32_t now, bool wifi_up, bool inert) {
  if (!c.on || inert) {
    bool was = s.busy;
    s.busy = false; s.need_connect = false; s.manual = false;
    s.up_prev = false;                    // weer aanzetten telt als een nieuwe verbinding
    return was ? NTP_ABORT : NTP_NONE;
  }
  if (!wifi_up) {
    bool was = s.busy;
    s.busy = false; s.up_prev = false;
    s.manual = false;                     // 'ntp nu' zonder wifi vervalt: geen poging dagen later uit het niets
    return was ? NTP_ABORT : NTP_NONE;
  }
  if (!s.up_prev) {                       // een nieuwe verbinding
    s.up_prev = true;
    s.settle_until = now + NTP_SETTLE_MS;
    s.fails = 0; s.has_retry = false;     // een nieuwe verbinding begint een nieuwe reeks
    if (!s.had_ok || (uint32_t)(now - s.last_ok) >= NTP_CONNECT_GAP_MS) s.need_connect = true;
  }
  if (s.busy) return NTP_NONE;
  if (!ntpPassed(now, s.settle_until)) return NTP_NONE;

  bool backoff = s.has_retry && !ntpPassed(now, s.retry_at);
  bool periodic = c.iv_h > 0 && s.has_next && ntpPassed(now, s.next_periodic);
  bool retry_due = s.has_retry && ntpPassed(now, s.retry_at);
  bool due = s.manual || ((s.need_connect || periodic || retry_due) && !backoff);
  if (!due) return NTP_NONE;
  s.manual = false;
  s.busy = true;
  return NTP_START;
}

/* De uitslag van een poging. `ok` = er is een bruikbaar antwoord gekomen. */
inline void ntpSchedDone(const NtpCfg& c, NtpSched& s, uint32_t now, bool ok) {
  s.busy = false;
  if (ok) {
    s.fails = 0; s.has_retry = false; s.need_connect = false;
    s.had_ok = true; s.last_ok = now;
    s.has_next = c.iv_h > 0;
    s.next_periodic = now + (uint32_t)c.iv_h * 3600000UL;
    return;
  }
  s.fails++;
  if (s.fails < NTP_FAILS_MAX) {
    s.has_retry = true;
    s.retry_at = now + NTP_RETRY_WAIT_MS[s.fails - 1];
    return;
  }
  /* Vier keer mis: deze reeks is op. Wachten op het volgende interval (of, bij
   * interval 0, op de volgende verbinding of een 'ntp nu'). */
  s.fails = 0; s.has_retry = false; s.need_connect = false;
  s.has_next = c.iv_h > 0;
  s.next_periodic = now + (uint32_t)c.iv_h * 3600000UL;
}
