// Host-test van ClockRule.h (de ene regel voor het zetten van de klok), en van de
// SNTP-parser en het NTP-schema in SntpLogic.h. Geen hardware.
#include "ClockRule.h"
#include "SntpLogic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("  FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// Hinnant days_from_civil, onafhankelijk van de firmware (die heeft hem ook, maar dit is de controle)
static int64_t days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2; const int64_t era = (y >= 0 ? y : y - 399) / 400; const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1; const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}
static uint32_t utc(int y, int m, int d, int hh = 0, int mm = 0, int ss = 0) { return (uint32_t)(days_from_civil(y, (unsigned)m, (unsigned)d) * 86400 + hh * 3600 + mm * 60 + ss); }

static uint32_t rs = 777;
static uint32_t rnd() { rs = rs * 1664525u + 1013904223u; return rs; }

// ------------------------------------------------------------------ ClockRule
static void testClock() {
  printf("1. ClockRule\n");
  CHECK(CLOCK_MIN_EPOCH == utc(2026, 6, 1), "CLOCK_MIN_EPOCH = 1 juni 2026: %lu vs %u", (unsigned long)CLOCK_MIN_EPOCH, utc(2026, 6, 1));
  CHECK(CLOCK_MIN_EPOCH == 1780272000UL, "en 1780272000");
  CHECK(CLOCK_MAX_EPOCH == utc(2100, 1, 1), "CLOCK_MAX_EPOCH = 1 jan 2100");
  CHECK(utc(2026, 3, 1) == 1772323200UL, "1 maart 2026 (koude 1.19-start) = 1772323200");
  CHECK(!clkPlausible(utc(2026, 3, 1)), "koude MeshCore 1.19-start telt als NIET gezet");
  CHECK(!clkPlausible(utc(2024, 5, 15)), "koude MeshCore 1.17-start telt als NIET gezet");
  CHECK(!clkPlausible(utc(2026, 5, 31, 23, 59, 59)) && clkPlausible(utc(2026, 6, 1)), "grens precies");
  CHECK(clkPlausible(utc(2026, 12, 15, 12)), "de echte datum (15 dec 2026) is plausibel");
  CHECK(!clkPlausible(0) && !clkPlausible(utc(2100, 1, 1)) && !clkPlausible(0xFFFFFFFFu), "nul, 2100 en 2106 niet");

  uint32_t now = utc(2026, 12, 15, 12);
  struct { const char* n; uint32_t now, ep; bool strict; ClkRes want; } t[] = {
    {"vooruit 1 uur", now, now + 3600, true, CLK_BIJGEZET}, {"vooruit 1 uur (site)", now, now + 3600, false, CLK_BIJGEZET},
    {"vooruit 1 jaar", now, (uint32_t)(now + 31536000UL), true, CLK_BIJGEZET},
    {"kleine stap 4 s", now, now + 4, true, CLK_GELIJK}, {"stap 5 s", now, now + 5, true, CLK_BIJGEZET},
    {"gelijk", now, now, true, CLK_GELIJK}, {"gelijk (site)", now, now, false, CLK_GELIJK},
    {"1 s terug", now, now - 1, true, CLK_VOOR}, {"1 s terug (site)", now, now - 1, false, CLK_VOOR},
    {"1 uur terug", now, now - 3600, true, CLK_VOOR}, {"1 uur terug (site)", now, now - 3600, false, CLK_VOOR},
    {"4 s terug", now, now - 4, true, CLK_VOOR},
    {"buiten venster: 2000", now, utc(2000, 1, 1), true, CLK_BUITEN}, {"buiten venster: 2100", now, utc(2100, 1, 1), true, CLK_BUITEN},
    {"buiten: nul", now, 0, true, CLK_BUITEN}, {"buiten: koude start 1.19", now, utc(2026, 3, 1), true, CLK_BUITEN},
    {"koude klok (1 mrt 2026) -> echte tijd", utc(2026, 3, 1), now, true, CLK_GEZET_KOUD},
    {"koude klok 1.17 -> echte tijd (site)", utc(2024, 5, 15), now, false, CLK_GEZET_KOUD},
    {"klok nul -> echte tijd", 0, now, true, CLK_GEZET_KOUD},
    {"koude klok maar de tijd is NOG ouder (strict)", utc(2026, 5, 1), utc(2026, 6, 2), true, CLK_GEZET_KOUD},
    {"klok na 2100 -> NTP: niet terug", utc(2101, 1, 1), now, true, CLK_VOOR},
    {"klok na 2100 -> site: wel gezet (oud gedrag)", utc(2101, 1, 1), now, false, CLK_GEZET_KOUD},
  };
  for (auto& c : t) { ClkRes r = clkDecide(c.now, c.ep, true, c.strict); CHECK(r == c.want, "%s: kreeg %d, verwacht %d", c.n, r, c.want); }
  CHECK(clkDecide(now, now + 100, false, true) == CLK_GEEN_MESH, "zonder klok geen uitslag");

  // de HARDE REGEL, brute kracht: nooit zetten tenzij vooruit
  long zet = 0, achteruit = 0;
  for (int i = 0; i < 4000000; i++) {
    uint32_t n = (i & 1) ? (CLOCK_MIN_EPOCH - 40000000UL + rnd() % 200000000UL) : rnd();
    uint32_t e = (i % 3 == 0) ? n + (rnd() % 100) - 50 : ((i % 3 == 1) ? CLOCK_MIN_EPOCH + rnd() % 300000000UL : rnd());
    for (int strict = 0; strict < 2; strict++) {
      ClkRes r = clkDecide(n, e, true, strict);
      if (r == CLK_GEZET_KOUD || r == CLK_BIJGEZET) {
        zet++;
        if (strict && !(e > n)) achteruit++;                         // NTP: nooit terug of gelijk
        if (r == CLK_BIJGEZET && !(e > n)) achteruit++;              // een gewone bijzetting is altijd vooruit
        if (!clkPlausible(e)) achteruit++;                           // en altijd binnen het venster
        if (r == CLK_BIJGEZET && e - n < CLOCK_OWN_MIN_STEP_S) achteruit++;
        if (r == CLK_GEZET_KOUD && clkPlausible(n)) achteruit++;     // 'koud' alleen als de klok onbetrouwbaar was
      }
    }
  }
  CHECK(achteruit == 0, "%ld schendingen van de harde regel in %ld zetten", achteruit, zet);
  CHECK(zet > 100000, "de brute kracht heeft echt gezet (%ld)", zet);
}

// ------------------------------------------------------------------- SNTP
static void mkReply(uint8_t* p, uint32_t oh, uint32_t ol, uint32_t unix_t, uint8_t li = 0, uint8_t vn = 4, uint8_t mode = 4, uint8_t stratum = 2) {
  memset(p, 0, 48);
  p[0] = (uint8_t)((li << 6) | (vn << 3) | mode); p[1] = stratum;
  uint32_t ntp = (uint32_t)((uint64_t)unix_t + NTP_UNIX_DELTA);       // mod 2^32 vanzelf: de era-overloop
  for (int i = 0; i < 4; i++) { p[24 + i] = (uint8_t)(oh >> (24 - 8 * i)); p[28 + i] = (uint8_t)(ol >> (24 - 8 * i)); p[40 + i] = (uint8_t)(ntp >> (24 - 8 * i)); }
  p[44] = 0x80;                                                       // fractie 0,5
}

static void testSntp() {
  printf("2. SNTP: pakket en antwoord\n");
  uint8_t q[48]; sntpBuild(q, 0x11223344, 0x55667788);
  CHECK(q[0] == 0x23 && q[40] == 0x11 && q[43] == 0x44 && q[44] == 0x55 && q[47] == 0x88 && q[1] == 0 && q[24] == 0, "vraag: LI0 VN4 modus3, zendtijdstip gevuld, rest nul (0x%02x)", q[0]);
  const uint32_t SRV = 0x0A0A0A0A, OH = 0xAABBCCDD, OL = 0x01020304;
  uint8_t r[64]; uint32_t u = 0;
  uint32_t nu = utc(2026, 12, 15, 12, 30, 15);
  mkReply(r, OH, OL, nu);
  CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_OK && u == nu, "geldig antwoord: %u vs %u", u, nu);
  CHECK(sntpParse(r, 64, SRV, SRV, OH, OL, &u) == SNTP_OK, "langer pakket (extensies) is ok");
  mkReply(r, OH, OL, nu, 0, 3); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_OK, "versie 3 is ok");
  mkReply(r, OH, OL, nu, 1); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_OK, "LI 1 (schrikkelseconde komt) is ok");
  mkReply(r, OH, OL, nu); CHECK(sntpParse(r, 48, SRV + 1, SRV, OH, OL, &u) == SNTP_BRON, "antwoord van de verkeerde server");
  mkReply(r, OH, OL, nu); CHECK(sntpParse(r, 47, SRV, SRV, OH, OL, &u) == SNTP_KORT && sntpParse(r, 0, SRV, SRV, OH, OL, &u) == SNTP_KORT && sntpParse(r, 20, SRV, SRV, OH, OL, &u) == SNTP_KORT, "afgekapt pakket");
  mkReply(r, OH, OL, nu, 0, 4, 4, 0); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_KOD, "kiss-of-death (stratum 0)");
  mkReply(r, OH, OL, nu, 3); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_LI, "leap-indicator 3: onsynchroon");
  mkReply(r, OH, OL, nu, 0, 4, 4, 16); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_STRATUM, "stratum 16");
  mkReply(r, OH, OL, nu, 0, 4, 4, 15); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_OK, "stratum 15 is ok");
  mkReply(r, OH, OL, nu, 0, 4, 3); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_MODE, "modus 3 (een vraag, geen antwoord)");
  mkReply(r, OH, OL, nu, 0, 4, 5); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_MODE, "modus 5 (broadcast) niet");
  mkReply(r, OH, OL, nu, 0, 2); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_VERSIE, "versie 2");
  mkReply(r, OH, OL, nu, 0, 5); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_VERSIE, "versie 5");
  mkReply(r, OH, OL ^ 1, nu); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_ORIGIN, "originate klopt niet (laag woord)");
  mkReply(r, OH ^ 0x80000000u, OL, nu); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_ORIGIN, "originate klopt niet (hoog woord)");
  mkReply(r, 0, 0, nu); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_ORIGIN, "geforceerd antwoord zonder onze vraag");
  mkReply(r, OH, OL, nu); memset(r + 40, 0, 8); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_NUL, "zendtijdstip nul");
  u = 12345; mkReply(r, OH, OL, nu, 3); sntpParse(r, 48, SRV, SRV, OH, OL, &u); CHECK(u == 12345, "bij een afwijzing blijft de uitvoer ongemoeid");

  printf("3. SNTP: tijdstippen, de era-overloop van 2036\n");
  CHECK(sntpToUnix(2208988800UL) == 0, "NTP 2208988800 = UNIX 0");
  CHECK(sntpToUnix(0xFFFFFFFFu) == utc(2036, 2, 7, 6, 28, 15), "laatste seconde van era 0: 7 feb 2036 06:28:15 (%u vs %u)", sntpToUnix(0xFFFFFFFFu), utc(2036, 2, 7, 6, 28, 15));
  CHECK(sntpToUnix(0) == utc(2036, 2, 7, 6, 28, 16), "eerste seconde van era 1: een seconde later");
  uint32_t t2040 = utc(2040, 1, 1), t2099 = utc(2099, 12, 31, 23, 59, 59);
  mkReply(r, OH, OL, t2040); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_OK && u == t2040, "2040 na de overloop: %u vs %u", u, t2040);
  mkReply(r, OH, OL, t2099); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_OK && u == t2099, "2099");
  mkReply(r, OH, OL, utc(2036, 2, 7, 6, 28, 15)); CHECK(sntpParse(r, 48, SRV, SRV, OH, OL, &u) == SNTP_OK && u == utc(2036, 2, 7, 6, 28, 15), "de laatste seconde van era 0");
  // verste verleden en toekomst: het antwoord is syntactisch goed, maar de KLOKREGEL wijst het af
  uint32_t nowc = utc(2026, 12, 15, 12);
  uint32_t extreem[] = { 0, 1, utc(1999, 12, 31), utc(2020, 1, 1), utc(2025, 12, 31), utc(2026, 5, 31), utc(2100, 1, 1), utc(2105, 1, 1), 0xFFFFFFFFu };
  for (uint32_t x : extreem) {
    mkReply(r, OH, OL, x); SntpRes pr = sntpParse(r, 48, SRV, SRV, OH, OL, &u);
    if (pr == SNTP_OK) CHECK(clkDecide(nowc, u, true, true) == CLK_BUITEN, "%u: de klokregel wijst af", x);
  }
  // NTP-tijden tussen 1968 en 1970 (hoge bit aan, onder 2208988800) bestaan niet en landen buiten het venster
  uint8_t z[48]; mkReply(z, OH, OL, 0);
  for (int i = 0; i < 4; i++) z[40 + i] = (uint8_t)(0x80000000u >> (24 - 8 * i));
  CHECK(sntpParse(z, 48, SRV, SRV, OH, OL, &u) == SNTP_OK && clkDecide(nowc, u, true, true) == CLK_BUITEN, "NTP-tijd uit 1968 -> buiten het venster");

  // fuzz: een willekeurig pakket mag nooit OK geven met een afzender/originate die niet klopt, en nooit crashen
  long fout = 0;
  for (int i = 0; i < 2000000; i++) {
    uint8_t b[60]; for (int k = 0; k < 60; k++) b[k] = (uint8_t)rnd();
    size_t len = rnd() % 60; uint32_t src = (rnd() & 1) ? SRV : SRV + 1;
    SntpRes res = sntpParse(b, len, src, SRV, OH, OL, &u);
    if (res == SNTP_OK && (src != SRV || len < 48 || sntpBE(b + 24) != OH || sntpBE(b + 28) != OL || (b[0] & 7) != 4 || (b[0] >> 6) == 3 || b[1] == 0 || b[1] >= 16)) fout++;
  }
  CHECK(fout == 0, "fuzz: %ld onterecht geaccepteerde pakketten", fout);
}

// ------------------------------------------------------------------ het schema
struct Sim {
  NtpCfg c; NtpSched s; uint32_t t; bool up; bool inert; int starts, aborts;
  Sim() { c.on = true; c.iv_h = 24; c.gw = false; ntpSchedReset(&s); t = 100000; up = false; inert = false; starts = aborts = 0; }
  NtpAct tick(uint32_t ms = 500) { t += ms; NtpAct a = ntpSchedStep(c, s, t, up, inert); if (a == NTP_START) starts++; if (a == NTP_ABORT) aborts++; return a; }
  // loop tot de eerste START (of `max` ms); geeft de tijd sinds nu, of -1
  long until_start(uint32_t max) { uint32_t t0 = t; while (t - t0 < max) { if (tick(500) == NTP_START) return (long)(t - t0); } return -1; }
};
static void testSched() {
  printf("4. NTP-schema\n");
  { Sim m; m.c.on = false; m.up = true; CHECK(m.until_start(100000000UL) == -1, "uit: nooit een poging"); }
  { Sim m; m.inert = true; m.up = true; CHECK(m.until_start(100000000UL) == -1, "veilige modus: nooit een poging"); }
  { Sim m; m.up = false; CHECK(m.until_start(100000000UL) == -1, "wifi niet verbonden: geen poging"); }
  { Sim m; m.up = true; long d = m.until_start(60000); CHECK(d >= 5000 && d <= 6000, "verbonden: poging na de rusttijd van 5 s (%ld ms)", d);
    CHECK(m.s.busy, "en de client staat op bezig"); }
  { Sim m; m.up = true; m.until_start(60000); ntpSchedDone(m.c, m.s, m.t, true);
    CHECK(m.until_start(24UL * 3600000UL - 2000) == -1, "na een succes geen poging binnen 24 u");
    long d = m.until_start(5000); CHECK(d >= 0 && d <= 3000, "en wel na 24 u (%ld ms)", d); }
  { Sim m; m.c.iv_h = 0; m.up = true; m.until_start(60000); ntpSchedDone(m.c, m.s, m.t, true);
    CHECK(m.until_start(1000UL * 3600000UL) == -1, "interval 0: nooit periodiek"); }
  { Sim m; m.c.iv_h = 168; m.up = true; m.until_start(60000); ntpSchedDone(m.c, m.s, m.t, true);
    CHECK(m.until_start(167UL * 3600000UL) == -1, "interval 168 u: niet voor 168 u");
    CHECK(m.until_start(2UL * 3600000UL) >= 0, "en daarna wel"); }
  { // mislukte reeks: 1, 5, 30 minuten, dan het interval
    Sim m; m.up = true; m.until_start(60000);
    ntpSchedDone(m.c, m.s, m.t, false);
    long d1 = m.until_start(10UL * 60000UL); CHECK(d1 >= 60000 - 500 && d1 <= 61000, "na de 1e mislukking: 1 min (%ld)", d1);
    ntpSchedDone(m.c, m.s, m.t, false);
    long d2 = m.until_start(20UL * 60000UL); CHECK(d2 >= 5 * 60000 - 500 && d2 <= 5 * 60000 + 1000, "na de 2e: 5 min (%ld)", d2);
    ntpSchedDone(m.c, m.s, m.t, false);
    long d3 = m.until_start(60UL * 60000UL); CHECK(d3 >= 30 * 60000 - 500 && d3 <= 30 * 60000 + 1000, "na de 3e: 30 min (%ld)", d3);
    ntpSchedDone(m.c, m.s, m.t, false);                                       // de 4e mislukking: reeks op
    CHECK(m.until_start(23UL * 3600000UL) == -1, "na vier mislukkingen: wachten op het volgende interval");
    CHECK(m.until_start(2UL * 3600000UL) >= 0, "dat komt 24 u later");
    CHECK(m.starts == 5, "in totaal 4 pogingen in de reeks + 1 periodiek (%d)", m.starts); }
  { // wifi valt weg midden in een poging: afbreken, geen mislukking
    Sim m; m.up = true; m.until_start(60000);
    m.up = false; NtpAct a = m.tick();
    CHECK(a == NTP_ABORT && !m.s.busy && m.s.fails == 0, "wifi weg tijdens een poging: ABORT zonder teller");
    m.t += 3600000UL * 5; m.up = true;
    long d = m.until_start(60000); CHECK(d >= 5000 && d <= 6000, "volgende verbinding: opnieuw een poging (%ld)", d); }
  { // een verbinding vlak na een succes vraagt niet opnieuw (netuitval-vensters die flapperen)
    Sim m; m.up = true; m.until_start(60000); ntpSchedDone(m.c, m.s, m.t, true);
    m.up = false; m.tick(); m.t += 2UL * 60000UL; m.up = true;
    CHECK(m.until_start(60000) == -1, "verbinding 2 min na een succes: geen nieuwe poging");
    m.up = false; m.tick(); m.t += 11UL * 60000UL; m.up = true;
    CHECK(m.until_start(60000) >= 0, "verbinding 13 min na het succes: wel"); }
  { // herstart: nieuwe toestand, eerste verbinding = poging
    Sim m; m.up = false; for (int i = 0; i < 40; i++) m.tick(); m.up = true;
    CHECK(m.until_start(60000) >= 0, "na een herstart: poging zodra wifi verbindt"); }
  { // handmatig: ook tijdens de wachttijd, niet zonder wifi
    Sim m; m.up = true; m.until_start(60000); ntpSchedDone(m.c, m.s, m.t, false);
    m.s.manual = true; long d = m.until_start(5000); CHECK(d >= 0 && d <= 1000, "'ntp nu' negeert de wachttijd (%ld)", d);
    Sim n; n.up = false; n.s.manual = true; n.tick(); n.up = true; CHECK(n.until_start(60000) >= 0, "(de normale verbindingspoging volgt)");
    Sim o; o.c.iv_h = 0; o.up = true; o.until_start(60000); ntpSchedDone(o.c, o.s, o.t, true); o.up = false; o.s.manual = true; o.tick();
    CHECK(!o.s.manual, "'ntp nu' zonder wifi vervalt"); }
  { // tijdens een poging komt er geen tweede
    Sim m; m.up = true; m.until_start(60000); long d = m.until_start(3600000UL); CHECK(d == -1 && m.starts == 1, "geen tweede poging tijdens een lopende"); }
  { // aan/uit terwijl wifi aan staat
    Sim m; m.c.on = false; m.up = true; m.until_start(60000); m.c.on = true;
    CHECK(m.until_start(60000) >= 0, "aanzetten met wifi aan = poging"); }
  // fuzz op de invarianten
  long bad = 0, starts = 0;
  for (int run = 0; run < 3000; run++) {
    Sim m; m.c.on = rnd() & 1 ? true : (rnd() % 8 != 0); m.c.iv_h = (uint16_t)(rnd() % 4 == 0 ? 0 : 1 + rnd() % 168);
    m.t = rnd(); bool busy = false; uint32_t busy_since = 0;
    for (int k = 0; k < 3000; k++) {
      if (rnd() % 50 == 0) m.up = !m.up;
      if (rnd() % 700 == 0) m.inert = !m.inert;
      if (rnd() % 900 == 0) m.c.on = !m.c.on;
      if (rnd() % 400 == 0) m.s.manual = true;
      uint32_t step = (rnd() % 10 == 0) ? (uint32_t)(rnd() % 7200000UL) : 500;
      bool was_backoff = m.s.has_retry && !ntpPassed(m.t + step, m.s.retry_at);
      bool was_manual = m.s.manual;
      NtpAct a = m.tick(step);
      if (a == NTP_START) {
        starts++;
        if (!m.up || !m.c.on || m.inert) bad++;                       // nooit zonder wifi, uit of in veilige modus
        if (busy) bad++;                                              // nooit twee tegelijk
        if (was_backoff && !was_manual) bad++;                        // wachttijd geldt, behalve voor 'nu'
        busy = true; busy_since = m.t;
      }
      if (a == NTP_ABORT) { if (!busy) bad++; busy = false; }
      if (busy && !m.s.busy && a != NTP_ABORT) bad++;                 // busy mag alleen eindigen via ABORT of Done
      if (busy && rnd() % 6 == 0 && m.up && m.c.on && !m.inert) { bool ok = rnd() % 3 == 0; ntpSchedDone(m.c, m.s, m.t, ok); busy = false; }
      if (m.s.fails >= NTP_FAILS_MAX) bad++;
      (void)busy_since;
    }
  }
  CHECK(bad == 0, "fuzz: %ld schendingen in %ld pogingen", bad, starts);
  CHECK(starts > 5000, "de fuzz heeft echt pogingen gedaan (%ld)", starts);
}

int main() {
  testClock();
  testSntp();
  testSched();
  printf("\n%d gelukt, %d mislukt\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
