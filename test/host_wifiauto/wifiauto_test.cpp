// Host-test voor de beslislogica van de energiemodus 'netuitval'.
//
// Bouwen en draaien (pc, geen hardware nodig):
//   g++ -std=c++11 -Wall -Wextra -O1 -I ../../examples/simple_repeater wifiauto_test.cpp -o wifiauto_test && ./wifiauto_test
//
// Dit test ALLEEN WifiAutoLogic.h: de pure beslissing. De hardware (wifi echt
// uitzetten, ping, IpMonitor) is hier niet bij; zie de lijst met hardwaretests
// in het verslag.

#include "WifiAutoLogic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("  FAIL (%s:%d): ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define MIN(n) ((uint32_t)(n) * 60000UL)
#define SEC(n) ((uint32_t)(n) * 1000UL)

// ------------------------------------------------------------ simulator


struct Run {
  WaCfg c; WaState s; WaObs o;
  uint32_t t, up0;   // up0: millis bij 'opstarten'
  int sleeps, wakes;
  Run() { waCfgDefaults(&c); waStateReset(&s); memset(&o, 0, sizeof(o)); t = 0; up0 = 0; sleeps = wakes = 0; o.wifi_on = true;
          for (int i = 0; i < WA_NIN; i++) o.in[i] = WA_U; }
  void sel(uint8_t fixed, int nmon = 0, bool or_logic = false) { c.fixed = fixed; c.nmon = (uint8_t)nmon; c.or_logic = or_logic; }
  void in(int i, WaTri v) { o.in[i] = v; }
  WaAct tick() {
    o.now = t; o.uptime_ms = t - up0;
    WaAct a = waStep(c, s, o);
    o.window_now = false;
    if (a == WA_ACT_SLEEP) { o.wifi_on = false; sleeps++; }
    if (a == WA_ACT_WAKE)  { o.wifi_on = true;  wakes++; }
    t += 500;
    return a;
  }
  // loop `ms` verder; geeft de eerste niet-NONE actie terug (of NONE)
  WaAct run(uint32_t ms, uint32_t* at = nullptr) {
    uint32_t end = t + ms;
    while ((int32_t)(t - end) < 0) { uint32_t tt = t; WaAct a = tick(); if (a != WA_ACT_NONE) { if (at) *at = tt; return a; } }
    return WA_ACT_NONE;
  }
};

// ------------------------------------------------- 1. waEval tabel (Kleene)

static WaTri refEval(int n, const WaTri* v, bool or_logic) {
  bool anyT = false, anyF = false, anyU = false;
  for (int i = 0; i < n; i++) { if (v[i] == WA_T) anyT = true; else if (v[i] == WA_F) anyF = true; else anyU = true; }
  if (n == 0) return WA_U;
  if (or_logic) return anyT ? WA_T : anyU ? WA_U : WA_F;
  return anyF ? WA_F : anyU ? WA_U : WA_T;
}

static void testEval() {
  printf("1. waEval: alle EN/OF-combinaties, 1..4 ingangen, drie waarden\n");
  int combos = 0;
  for (int n = 1; n <= 4; n++) {
    int total = 1; for (int i = 0; i < n; i++) total *= 3;
    for (int code = 0; code < total; code++) {
      WaTri v[4]; int c = code;
      for (int i = 0; i < n; i++) { v[i] = (WaTri)(c % 3); c /= 3; }
      WaTri in[WA_NIN]; for (int i = 0; i < WA_NIN; i++) in[i] = WA_T;   // niet-gekozen ingangen staan op T: mogen niet meetellen
      uint32_t sel = 0;
      for (int i = 0; i < n; i++) { in[i] = v[i]; sel |= 1u << i; }
      for (int lg = 0; lg < 2; lg++) {
        WaTri r = waEval(sel, lg == 1, in);
        WaTri e = refEval(n, v, lg == 1);
        CHECK(r == e, "n=%d code=%d %s: kreeg %d, verwacht %d", n, code, lg ? "OF" : "EN", r, e);
        // veiligheid: een onbekende ingang maakt een EN nooit waar
        bool hasU = false; for (int i = 0; i < n; i++) if (v[i] == WA_U) hasU = true;
        if (lg == 0 && hasU) CHECK(r != WA_T, "EN met onbekende ingang mag niet waar zijn");
        combos++;
      }
    }
  }
  WaTri in[WA_NIN]; for (int i = 0; i < WA_NIN; i++) in[i] = WA_T;
  CHECK(waEval(0, false, in) == WA_U, "lege regel (EN) moet onbekend zijn");
  CHECK(waEval(0, true, in) == WA_U, "lege regel (OF) moet onbekend zijn");
  for (int i = 0; i < WA_NIN; i++) in[i] = (WaTri)7;                     // rommel
  CHECK(waEval(0xFFFFFu, true, in) == WA_U, "ongeldige waarden zijn onbekend");
  printf("   %d combinaties doorgerekend\n", combos);
}

// ------------------------------------------------- 2. invoerafleiding

static void testInputs() {
  printf("2. van meting naar ingangswaarde\n");
  CHECK(waWifiInput(true, true, false, 0) == WA_F, "verbonden = onwaar");
  CHECK(waWifiInput(true, false, false, 0) == WA_T, "niet verbonden buiten venster = waar");
  CHECK(waWifiInput(true, false, true, 5000) == WA_U, "in venster eerste 15 s = onbekend");
  CHECK(waWifiInput(true, false, true, WA_STA_FAIR_MS) == WA_T, "in venster na 15 s = waar");
  CHECK(waWifiInput(false, false, false, 99999) == WA_U, "zonder SSID = onbekend");
  CHECK(waPwInput(false, 2) == WA_U && waPwInput(true, 0) == WA_U && waPwInput(true, 1) == WA_F && waPwInput(true, 2) == WA_T, "PowerWatch");
  CHECK(waBattInput(false, 0, 50, WA_U) == WA_U, "accu onbekend");
  CHECK(waBattInput(true, 49, 50, WA_U) == WA_T && waBattInput(true, 50, 50, WA_U) == WA_F, "accu grens");
  CHECK(waBattInput(true, 51, 50, WA_T) == WA_T, "accu hysterese houdt waar vast");
  CHECK(waBattInput(true, 52, 50, WA_T) == WA_F, "accu hysterese laat los");
  CHECK(waGwInput(false, true, 5, false, 5) == WA_U && waGwInput(true, false, 5, false, 5) == WA_U && waGwInput(true, true, 0, false, 0) == WA_U, "gateway onbekend");
  CHECK(waGwInput(true, true, 3, true, 0) == WA_F && waGwInput(true, true, 2, false, 2) == WA_U && waGwInput(true, true, 3, false, 3) == WA_T, "gateway 3 fouten");
  CHECK(waMonInput(true, true, true, true, 0, 7) == WA_U, "monitor zonder verse meting = onbekend (oude uitslag telt niet)");
  CHECK(waMonInput(true, true, true, true, 1, 1) == WA_U, "een mislukking = nog onbekend");
  CHECK(waMonInput(true, true, true, true, 2, 2) == WA_T, "twee mislukkingen = waar");
  CHECK(waMonInput(true, true, true, true, 3, 0) == WA_F, "geslaagd = onwaar");
  CHECK(waMonInput(true, true, true, false, 9, 9) == WA_U, "zonder verbinding onbekend");
  CHECK(waMonInput(false, true, true, true, 9, 9) == WA_U && waMonInput(true, false, true, true, 9, 9) == WA_U && waMonInput(true, true, false, true, 9, 9) == WA_U, "ipm uit / bestaat niet / monitor uit = onbekend");
  CHECK(waMonInput(true, true, true, true, 2, 1) == WA_U, "fouten<2 na twee metingen kan niet voorkomen maar is onbekend");
}

// ------------------------------------------------- 3. configgrenzen

static void testCfg() {
  printf("3. instellingsgrenzen\n");
  WaCfg c; waCfgDefaults(&c);
  CHECK(waCfgValid(c) && !c.on && c.fixed == 0, "standaard geldig en UIT");
  struct { const char* n; void (*f)(WaCfg*); } bad[] = {
    {"wacht 1", [](WaCfg* x){ x->wait_min = 1; }}, {"wacht 0", [](WaCfg* x){ x->wait_min = 0; }}, {"wacht 1441", [](WaCfg* x){ x->wait_min = 1441; }},
    {"interval 4", [](WaCfg* x){ x->every_min = 4; }}, {"interval 0", [](WaCfg* x){ x->every_min = 0; }},
    {"venster 19", [](WaCfg* x){ x->win_s = 19; }}, {"venster 601", [](WaCfg* x){ x->win_s = 601; }},
    {"start 9", [](WaCfg* x){ x->grace_min = 9; }}, {"accu 4", [](WaCfg* x){ x->batt_pct = 4; }}, {"accu 96", [](WaCfg* x){ x->batt_pct = 96; }},
    {"fixed 16", [](WaCfg* x){ x->fixed = 16; }}, {"nmon 17", [](WaCfg* x){ x->nmon = 17; }},
    {"venster>=interval", [](WaCfg* x){ x->every_min = 5; x->win_s = 200; }},
  };
  for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    WaCfg d; waCfgDefaults(&d); bad[i].f(&d);
    CHECK(!waCfgValid(d), "'%s' had ongeldig moeten zijn", bad[i].n);
  }
  WaCfg lo; waCfgDefaults(&lo); lo.wait_min = WA_WAIT_MIN; lo.every_min = WA_EVERY_MIN; lo.win_s = WA_WIN_MIN; lo.grace_min = WA_GRACE_MIN; lo.batt_pct = WA_BATT_LO;
  CHECK(waCfgValid(lo), "ondergrenzen zelf zijn geldig");
  WaCfg hi; waCfgDefaults(&hi); hi.wait_min = WA_WAIT_MAX; hi.every_min = WA_EVERY_MAX; hi.win_s = WA_WIN_MAX; hi.grace_min = WA_GRACE_MAX; hi.batt_pct = WA_BATT_HI;
  CHECK(waCfgValid(hi), "bovengrenzen zelf zijn geldig");
  CHECK(waSelMask(c) == 0, "lege selectie = lege mask");
  c.fixed = 5; c.nmon = 2; CHECK(waSelMask(c) == (1u | 4u | (1u << 4) | (1u << 5)), "mask vaste + monitors");
}

// ------------------------------------------------- 4. scenario's

static void testScenarios() {
  printf("4. scenario's\n");
  { // a. uit = niets, nooit
    Run r; r.sel(1); r.c.on = false; r.in(WA_IN_WIFI, WA_T);
    CHECK(r.run(MIN(600)) == WA_ACT_NONE, "modus uit: nooit slapen");
  }
  { // b. inert
    Run r; r.sel(1); r.c.on = true; r.o.inert = true; r.in(WA_IN_WIFI, WA_T);
    CHECK(r.run(MIN(600)) == WA_ACT_NONE, "inert (zuinig/veilig): nooit slapen");
  }
  { // c. geen ingang
    Run r; r.sel(0); r.c.on = true;
    CHECK(r.run(MIN(600)) == WA_ACT_NONE, "regel zonder ingang doet niets");
  }
  { // d. netuitval: wifi weg, na startvenster + wachttijd uit
    Run r; r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    uint32_t at = 0; WaAct a = r.run(MIN(120), &at);
    CHECK(a == WA_ACT_SLEEP, "slaapt bij netuitval");
    CHECK(at >= MIN(30) + MIN(10) - 500 && at <= MIN(30) + MIN(10) + 1000, "slaapt pas na startvenster (30) + wacht (10): %u s", at / 1000);
  }
  { // d2. startvenster en regel die al waar is vanaf boot: telt pas na venster
    Run r; r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    CHECK(r.run(MIN(39)) == WA_ACT_NONE, "binnen startvenster + wacht: nog aan");
  }
  { // e. flapperen reset de teller
    Run r; r.t = MIN(40); r.up0 = 0; r.sel(1); r.c.on = true;
    r.in(WA_IN_WIFI, WA_T); r.run(MIN(9));
    r.in(WA_IN_WIFI, WA_F); r.run(SEC(1));
    r.in(WA_IN_WIFI, WA_T);
    CHECK(r.run(MIN(9)) == WA_ACT_NONE, "9 min waar na een onderbreking: nog aan");
    CHECK(r.run(MIN(2)) == WA_ACT_SLEEP, "na 10 min aaneengesloten: uit");
  }
  { // e2. onbekend onderbreekt ook
    Run r; r.t = MIN(40); r.sel(1); r.c.on = true;
    r.in(WA_IN_WIFI, WA_T); r.run(MIN(9));
    r.in(WA_IN_WIFI, WA_U); r.run(SEC(1));
    r.in(WA_IN_WIFI, WA_T);
    CHECK(r.run(MIN(9)) == WA_ACT_NONE, "onbekend telt niet als waar");
  }
  { // f. EN met onbekende ingang
    Run r; r.t = MIN(40); r.sel(1 | 4); r.c.on = true; r.in(WA_IN_WIFI, WA_T); r.in(WA_IN_PW, WA_U);
    CHECK(r.run(MIN(300)) == WA_ACT_NONE, "EN(waar, onbekend): nooit uit");
    r.in(WA_IN_PW, WA_T);
    CHECK(r.run(MIN(12)) == WA_ACT_SLEEP, "EN(waar, waar): uit");
  }
  { // f2. OF
    Run r; r.t = MIN(40); r.sel(1 | 4, 0, true); r.c.on = true; r.in(WA_IN_WIFI, WA_F); r.in(WA_IN_PW, WA_U);
    CHECK(r.run(MIN(300)) == WA_ACT_NONE, "OF(onwaar, onbekend): nooit uit");
    r.in(WA_IN_WIFI, WA_U); r.in(WA_IN_PW, WA_T);
    CHECK(r.run(MIN(12)) == WA_ACT_SLEEP, "OF(onbekend, waar): uit");
  }
  { // f3. monitors x en y beide weg -> uit (AND over monitors)
    Run r; r.t = MIN(40); r.sel(0, 2); r.c.on = true;
    r.in(WA_IN_MON0, WA_T); r.in(WA_IN_MON0 + 1, WA_F);
    CHECK(r.run(MIN(300)) == WA_ACT_NONE, "x weg, y op: aan");
    r.in(WA_IN_MON0 + 1, WA_T);
    CHECK(r.run(MIN(12)) == WA_ACT_SLEEP, "x en y weg: uit");
  }
  { // g. geblokkeerd: tellen stopt, en bij slaap meteen wakker
    Run r; r.t = MIN(40); r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    r.run(MIN(9)); r.o.blocked = true; r.run(MIN(30));
    CHECK(r.sleeps == 0, "geblokkeerd: nooit slapen");
    r.o.blocked = false;
    CHECK(r.run(MIN(9)) == WA_ACT_NONE, "na de blokkade telt de regel opnieuw vanaf nul");
    CHECK(r.run(MIN(2)) == WA_ACT_SLEEP, "en slaapt daarna");
    r.o.blocked = true;
    CHECK(r.run(SEC(2)) == WA_ACT_WAKE, "blokkade terwijl wifi uit: aanzetten");
    CHECK(r.s.phase == WA_PH_WATCH, "terug in WATCH");
  }
  { // h. venstercyclus: netuitval blijft -> venster T -> weer uit
    Run r; r.t = MIN(40); r.sel(1 | 4); r.c.on = true; r.in(WA_IN_WIFI, WA_T); r.in(WA_IN_PW, WA_T);
    CHECK(r.run(MIN(12)) == WA_ACT_SLEEP, "uit");
    uint32_t at = 0; uint32_t t0 = r.t;
    CHECK(r.run(MIN(25), &at) == WA_ACT_WAKE, "venster volgt");
    CHECK(at - t0 >= MIN(20) - 1000 && at - t0 <= MIN(20) + 1000, "venster na 20 min: %u s", (at - t0) / 1000);
    // in het venster: wifi nog niet verbonden -> eerst onbekend
    r.in(WA_IN_WIFI, WA_U);
    CHECK(r.run(SEC(10)) == WA_ACT_NONE && r.s.phase == WA_PH_WINDOW, "venster wacht op de verbinding");
    r.in(WA_IN_WIFI, WA_T);
    CHECK(r.run(SEC(2)) == WA_ACT_SLEEP, "regel waar in het venster: weer uit");
    CHECK(r.s.phase == WA_PH_SLEEP, "SLEEP");
  }
  { // i. venster F: net is terug -> wifi blijft aan, terug naar WATCH
    Run r; r.t = MIN(40); r.sel(1 | 4, 0, true); r.c.on = true; r.in(WA_IN_WIFI, WA_T); r.in(WA_IN_PW, WA_T);
    r.run(MIN(12)); r.run(MIN(21));
    CHECK(r.s.phase == WA_PH_WINDOW && r.o.wifi_on, "venster open");
    r.in(WA_IN_WIFI, WA_F); r.in(WA_IN_PW, WA_F);
    CHECK(r.run(SEC(2)) == WA_ACT_NONE && r.s.phase == WA_PH_WATCH, "net terug: WATCH, wifi aan");
    CHECK(r.o.wifi_on, "wifi staat aan");
    CHECK(r.run(MIN(120)) == WA_ACT_NONE, "en blijft aan zolang de regel onwaar is");
  }
  { // j. venster U tot einde: twijfel = aan
    Run r; r.t = MIN(40); r.sel(1 | 2); r.c.on = true; r.in(WA_IN_WIFI, WA_T); r.in(WA_IN_GW, WA_T);
    r.run(MIN(12)); r.run(MIN(21));
    CHECK(r.s.phase == WA_PH_WINDOW, "venster open");
    r.in(WA_IN_GW, WA_U);
    CHECK(r.run(SEC(59)) == WA_ACT_NONE && r.s.phase == WA_PH_WINDOW, "nog binnen venster");
    CHECK(r.run(SEC(3)) == WA_ACT_NONE && r.s.phase == WA_PH_WATCH && r.o.wifi_on, "venster om, nog onbekend: wifi blijft AAN");
    CHECK(r.run(MIN(300)) == WA_ACT_NONE, "en blijft aan zolang het onbekend is");
  }
  { // k. lading terug terwijl wifi uit staat -> venster (ook voor het schema)
    Run r; r.t = MIN(40); r.sel(1 | 4, 0, true); r.c.on = true; r.in(WA_IN_WIFI, WA_T); r.in(WA_IN_PW, WA_T);
    r.run(MIN(12));
    r.run(MIN(5));                                // 5 min in de slaap, schema zegt 20
    r.in(WA_IN_PW, WA_F);
    uint32_t at = 0, t0 = r.t;
    CHECK(r.run(SEC(10), &at) == WA_ACT_WAKE, "PowerWatch ziet weer lading: venster volgt direct");
    CHECK(at - t0 < SEC(3), "binnen enkele seconden");
    CHECK(r.s.why == WA_WHY_EDGE, "reden = ingang verbeterd");
  }
  { // k2. flapperen van PowerWatch: gat van 2 min tussen vensters
    Run r; r.t = MIN(40); r.sel(4, 0, true); r.c.on = true; r.in(WA_IN_PW, WA_T);
    r.run(MIN(12));
    r.run(MIN(19) + SEC(40));                     // net voor het eerste schemavenster...
    r.o.window_now = false;
    // forceer een venster via de schema-tijd
    r.run(SEC(40));
    CHECK(r.s.phase == WA_PH_WINDOW, "schemavenster");
    r.in(WA_IN_PW, WA_T);
    r.run(SEC(5));                                // PW T -> regel T -> slaap
    CHECK(r.s.phase == WA_PH_SLEEP, "weer slapen");
    r.run(SEC(1)); r.in(WA_IN_PW, WA_F); uint32_t t0 = r.t; uint32_t at = 0;
    CHECK(r.run(MIN(3), &at) == WA_ACT_WAKE, "edge geeft venster");
    CHECK(at - t0 >= SEC(100) && at - t0 <= SEC(125), "maar pas na het gat van 2 min sinds vorig venster: %u s", (at - t0) / 1000);
  }
  { // l. handmatig wifi aan terwijl uit (wifi ap): wint, regel telt 30 min niet
    Run r; r.t = MIN(40); r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    r.run(MIN(12));
    r.o.wifi_on = true;                            // iemand deed 'wifi ap'
    CHECK(r.run(SEC(2)) == WA_ACT_NONE && r.s.phase == WA_PH_WATCH, "WATCH");
    CHECK(r.run(MIN(29)) == WA_ACT_NONE, "30 min vrij");
    CHECK(r.run(MIN(12)) == WA_ACT_SLEEP, "daarna telt de regel weer en gaat hij uit");
  }
  { // m. modus uit terwijl wifi uit: wakker
    Run r; r.t = MIN(40); r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    r.run(MIN(12));
    r.c.on = false;
    CHECK(r.run(SEC(2)) == WA_ACT_WAKE, "modus uitgezet: wifi weer aan");
  }
  { // m2. zelfde bij inert (zuinig gekozen) en bij ingangen leeg
    Run r; r.t = MIN(40); r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    r.run(MIN(12)); r.o.inert = true;
    CHECK(r.run(SEC(2)) == WA_ACT_WAKE, "inert geworden terwijl uit: wakker");
    Run q; q.t = MIN(40); q.sel(1); q.c.on = true; q.in(WA_IN_WIFI, WA_T);
    q.run(MIN(12)); q.sel(0);
    CHECK(q.run(SEC(2)) == WA_ACT_WAKE, "ingangen gewist terwijl uit: wakker");
  }
  { // n. alert pending houdt de slaap maximaal 2 minuten tegen
    Run r; r.t = MIN(40); r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T); r.o.alert_pending = true;
    r.run(MIN(10) - SEC(2));
    CHECK(r.sleeps == 0, "nog niet");
    uint32_t at = 0, t0 = r.t;
    CHECK(r.run(MIN(5), &at) == WA_ACT_SLEEP, "slaapt uiteindelijk toch");
    CHECK(at - t0 >= WA_PENDING_CAP_MS - 1500, "pas na de 2 min cap bij hangende melding (%u s)", (at - t0) / 1000);
    Run q; q.t = MIN(40); q.sel(1); q.c.on = true; q.in(WA_IN_WIFI, WA_T); q.o.alert_pending = true;
    q.run(MIN(10) + SEC(30)); q.o.alert_pending = false;
    CHECK(q.run(SEC(2)) == WA_ACT_SLEEP, "melding verstuurd: meteen uit");
  }
  { // o. netwerkingangen tellen niet mee terwijl wifi uit staat (zelfs al zou de aanroeper ze T geven)
    Run r; r.t = MIN(40); r.sel(1 | 4); r.c.on = true; r.in(WA_IN_WIFI, WA_T); r.in(WA_IN_PW, WA_T);
    r.run(MIN(12));
    r.in(WA_IN_WIFI, WA_F);                        // zou een EN onwaar maken, maar is niet te meten
    r.run(SEC(5));
    CHECK(r.s.last_res == WA_U, "EN(wifi onbekend door slaap, PW waar) = onbekend, niet onwaar (res=%d)", r.s.last_res);
  }
  { // p. het startvenster na herstart, ook als de regel al waar is
    Run r; r.t = MIN(50); r.up0 = MIN(50); r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    CHECK(r.run(MIN(39)) == WA_ACT_NONE, "net opgestart: 39 min nog aan");
    CHECK(r.run(MIN(3)) == WA_ACT_SLEEP, "na 30+10 min uit");
  }
  { // q. 'netuitval nu'
    Run r; r.t = MIN(40); r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    r.run(MIN(12));
    r.o.window_now = true;
    CHECK(r.run(SEC(2)) == WA_ACT_WAKE && r.s.why == WA_WHY_NOW, "nu-venster");
  }
  { // r. venster en wifi_on false (iets anders legde hem uit)
    Run r; r.t = MIN(40); r.sel(1); r.c.on = true; r.in(WA_IN_WIFI, WA_T);
    r.run(MIN(12)); r.run(MIN(21));
    r.o.wifi_on = false;
    r.tick();
    CHECK(r.s.phase == WA_PH_SLEEP, "terug naar SLEEP met nieuw schema");
  }
  { // s. gewone onwaarde: netwerk is goed -> nooit uit, ook na een dag
    Run r; r.t = MIN(40); r.sel(1 | 2, 0, true); r.c.on = true; r.in(WA_IN_WIFI, WA_F); r.in(WA_IN_GW, WA_F);
    CHECK(r.run(MIN(24 * 60)) == WA_ACT_NONE, "gezond netwerk: wifi blijft een dag aan");
  }
}

// ------------------------------------------------- 5. fuzz met invarianten

static uint32_t rs = 12345;
static uint32_t rnd() { rs = rs * 1664525u + 1013904223u; return rs >> 8; }

static void testFuzz() {
  printf("5. fuzz: willekeurige instellingen en waarnemingen, invarianten\n");
  long steps = 0, sleeps = 0, bad = 0;
  for (int run = 0; run < 3000; run++) {
    Run r;
    r.c.on = (rnd() % 4) != 0;
    r.c.fixed = (uint8_t)(rnd() & 15);
    r.c.nmon = (uint8_t)(rnd() % 4);
    r.c.or_logic = rnd() & 1;
    r.c.wait_min = (uint16_t)(WA_WAIT_MIN + rnd() % 6);
    r.c.every_min = (uint16_t)(WA_EVERY_MIN + rnd() % 8);
    r.c.win_s = (uint16_t)(WA_WIN_MIN + rnd() % 60);
    r.c.grace_min = (uint16_t)(WA_GRACE_MIN + rnd() % 20);
    if (!waCfgValid(r.c)) { r.c.every_min = 20; r.c.win_s = 60; }
    r.t = rnd() % MIN(120);
    r.up0 = r.t - (rnd() % MIN(90));
    bool hasTrue = false; (void)hasTrue;
    // een 'stabiele wereld': waarden veranderen zelden, zodat de regel lang genoeg waar kan blijven
    for (int i = 0; i < WA_NIN; i++) r.o.in[i] = (WaTri)(rnd() % 3);
    for (int k = 0; k < 4000; k++) {
      if (rnd() % 60 == 0) { int i = rnd() % WA_NIN; r.o.in[i] = (WaTri)(rnd() % 3); }
      if (rnd() % 400 == 0) r.o.blocked = !r.o.blocked;
      if (rnd() % 900 == 0) r.o.inert = !r.o.inert;
      if (rnd() % 700 == 0) r.o.alert_pending = !r.o.alert_pending;
      if (rnd() % 300 == 0) r.o.window_now = true;
      if (rnd() % 1500 == 0) r.c.on = !r.c.on;
      if (rnd() % 1200 == 0) r.o.wifi_on = true;              // iemand zet wifi aan
      if (rnd() % 1500 == 0) { r.c.fixed = (uint8_t)(rnd() & 15); }
      // wat de aanroeper doorgeeft is soms ook rommel
      uint32_t before_t = r.t; (void)before_t;
      bool was_on = r.o.wifi_on;
      WaObs snap = r.o; snap.now = r.t; snap.uptime_ms = r.t - r.up0;
      uint8_t ph_before = r.s.phase;
      WaAct a = r.tick();
      steps++;
      if (a == WA_ACT_SLEEP) {
        sleeps++;
        WaTri in[WA_NIN];
        for (int i = 0; i < WA_NIN; i++) in[i] = snap.in[i];
        WaTri res = waEval(waSelMask(r.c), r.c.or_logic, in);
        bool ok = true;
        if (!r.c.on) ok = false;
        if (snap.inert) ok = false;
        if (snap.blocked) ok = false;
        if (waSelMask(r.c) == 0) ok = false;
        if (!was_on) ok = false;                               // slapen terwijl hij al uit is
        if (res != WA_T) ok = false;                           // alleen een waarde T mag
        if (snap.uptime_ms < (uint32_t)r.c.grace_min * 60000UL && ph_before == WA_PH_WATCH) ok = false;
        if (!ok) { bad++; if (bad < 5) printf("  schending: on=%d inert=%d blk=%d sel=%x was_on=%d res=%d\n", r.c.on, snap.inert, snap.blocked, waSelMask(r.c), was_on, res); }
      }
      // invariant: in WATCH/IDLE staat wifi niet uit door ons; SLEEP => wifi_on false of een andere reden
      if (r.s.phase == WA_PH_SLEEP && r.o.wifi_on && a == WA_ACT_NONE) { /* iemand zette hem aan; volgende stap corrigeert */ }
    }
  }
  CHECK(bad == 0, "%ld invariantschendingen", bad);
  printf("   %ld stappen, %ld slaapacties, %ld schendingen\n", steps, sleeps, bad);
  CHECK(sleeps > 100, "de fuzz moet ook echt slaapacties opgeleverd hebben (%ld)", sleeps);
}

int main() {
  testEval();
  testInputs();
  testCfg();
  testScenarios();
  testFuzz();
  printf("\n%d gelukt, %d mislukt\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
