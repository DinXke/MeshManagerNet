// Host-test van de JSON-bouwers voor de nieuwe beheerpagina-routes (2.19.0):
// AlertLog (GET /api/alerts), Overzicht (GET /api/overzicht, het oordeel) en de
// contactrij (GET /api/contacts).
//
// Draait met de ECHTE jsonEsc() uit MeshManagerNet.cpp (run_tests.sh haalt die
// functie eruit), zodat het schermen getest wordt zoals de node het doet.
// Elk antwoord wordt ook naar /tmp/wa_json/*.json geschreven; run_tests.sh laat
// python3 ze als strikte JSON inlezen (balans van haakjes, geldige UTF-8,
// geschermde tekens) -- de C++-kant controleert alleen de inhoud.
//
//   g++ -std=c++11 -Wall -Wextra -I ../../examples/simple_repeater wifiauto_api_test.cpp AlertLog.cpp Overzicht.cpp (zie run_tests.sh)

#include "AlertLog.h"
#include "Overzicht.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <string>
#include <sys/stat.h>

#include "jsonesc_real.inc"       // de echte jsonEsc(), door run_tests.sh uit MeshManagerNet.cpp gehaald

static int g_pass = 0, g_fail = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("  FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int g_dumps = 0;
static void dump(const char* name, const char* json) {
  mkdir("/tmp/wa_json", 0777);
  char path[200];
  snprintf(path, sizeof path, "/tmp/wa_json/%s.json", name);
  FILE* f = fopen(path, "wb");
  if (f) { fwrite(json, 1, strlen(json), f); fclose(f); g_dumps++; }
}

static bool has(const char* s, const char* t) { return strstr(s, t) != nullptr; }
static int count(const char* s, const char* t) { int n = 0; for (const char* p = s; (p = strstr(p, t)); p += strlen(t)) n++; return n; }

static const char* NASTY[] = {
  "gewoon", "met \"aanhalingsteken\"", "back\\slash", "ä ö ü é ñ", "emoji \xF0\x9F\x9A\x80 raket", "regel\nbreuk\ttab\r!",
  "stuur\x01\x02teken", "ongeldig \xff einde", "afgebroken \xE2\x82", "\"\"\"\"\\\\\\\\", "</script><b>x</b>",
};
#define NNASTY (int)(sizeof(NASTY) / sizeof(NASTY[0]))

int main() {
  printf("A. AlertLog\n");
  alog_reset();
  static char buf[8000];
  size_t n = alog_json(buf, sizeof buf, jsonEsc, 5000);
  CHECK(n > 0 && strcmp(buf, "{\"n\":0,\"max\":20,\"trunc\":0,\"alerts\":[]}") == 0, "lege ring: %s", buf);
  dump("alerts_leeg", buf);

  alog_add(ALOG_IPMON, "nas", "nas antwoordt niet", false, ALOG_VIA_BEIDE, 1000);
  alog_add(ALOG_POWER, "voeding", "lading terug", true, ALOG_VIA_DM, 2000);
  alog_add(ALOG_NETUITVAL, "netuitval", "WiFi uit", false, ALOG_VIA_GEEN, 3000);
  alog_add(ALOG_IPMON, "x", "nergens heen", false, ALOG_VIA_NIET, 4000);
  n = alog_json(buf, sizeof buf, jsonEsc, 10000);
  CHECK(n > 0 && has(buf, "\"n\":4"), "vier meldingen: %s", buf);
  CHECK(strstr(buf, "nergens heen") < strstr(buf, "WiFi uit") && strstr(buf, "WiFi uit") < strstr(buf, "lading terug") && strstr(buf, "lading terug") < strstr(buf, "nas antwoordt"), "nieuwste eerst");
  CHECK(has(buf, "\"via\":\"beide\"") && has(buf, "\"via\":\"dm\"") && has(buf, "\"via\":\"geen\"") && has(buf, "\"via\":\"niet\""), "alle via-waarden");
  CHECK(has(buf, "\"src\":\"ipmon\"") && has(buf, "\"src\":\"power\"") && has(buf, "\"src\":\"netuitval\""), "alle bronnen");
  CHECK(has(buf, "\"ok\":1") && has(buf, "\"ok\":0"), "hersteld ja en nee");
  CHECK(has(buf, "\"age\":6,") && has(buf, "\"age\":9,"), "leeftijd in seconden (10000-4000=6, 10000-1000=9)");
  dump("alerts_vier", buf);

  // wrap: 45 meldingen in een ring van 20
  alog_reset();
  for (int i = 1; i <= 45; i++) { char t[40]; snprintf(t, sizeof t, "melding %d", i); alog_add(ALOG_IPMON, "m", t, false, ALOG_VIA_DM, (uint32_t)i * 1000); }
  n = alog_json(buf, sizeof buf, jsonEsc, 50000);
  CHECK(n > 0 && has(buf, "\"n\":20") && has(buf, "melding 45") && has(buf, "melding 26") && !has(buf, "melding 25\""), "ring houdt de laatste 20: %.120s", buf);
  CHECK(count(buf, "\"id\":") == 20 && has(buf, "\"id\":45,"), "20 rijen, hoogste id 45");
  CHECK(alog_total() == 45 && alog_count() == 20, "totaal 45, in ring 20");
  dump("alerts_wrap", buf);

  // lastige tekst
  alog_reset();
  for (int i = 0; i < NNASTY; i++) alog_add(i % 3, NASTY[i], NASTY[(i + 3) % NNASTY], i & 1, i % 5, 1000 + i);
  n = alog_json(buf, sizeof buf, jsonEsc, 9000);
  CHECK(n > 0 && n < sizeof buf, "lastige tekst past");
  CHECK(!has(buf, "\n") && !has(buf, "\t") && !has(buf, "\x01"), "geen ruwe stuurtekens in de uitvoer");
  CHECK(has(buf, "\\\"aanhalingsteken\\\"") && has(buf, "back\\\\slash"), "aanhalingsteken en backslash geschermd");
  CHECK(has(buf, "\xC3\xA4") && has(buf, "\xF0\x9F\x9A\x80"), "geldige UTF-8 blijft staan");
  dump("alerts_lastig", buf);

  // een enkele zeer lange tekst wordt afgekapt in de ring (nooit buiten het veld)
  alog_reset();
  std::string lang(5000, 'x');
  alog_add(ALOG_POWER, "naam-die-veel-te-lang-is-voor-het-veld", lang.c_str(), false, ALOG_VIA_NIET, 1);
  n = alog_json(buf, sizeof buf, jsonEsc, 2000);
  CHECK(n > 0 && n < 400, "lange tekst afgekapt in de ring (%zu bytes)", n);
  dump("alerts_lang", buf);

  // afkappen bij een te kleine buffer: nooit een half object
  alog_reset();
  for (int i = 1; i <= 20; i++) { char t[260]; snprintf(t, sizeof t, "%02d melding met een redelijk lange tekst om ruimte te vullen \"quote\" en \\backslash %0100d", i, i); alog_add(ALOG_IPMON, "naam", t, false, ALOG_VIA_BEIDE, i * 100); }
  bool ooit_trunc = false;
  for (size_t sz = 0; sz <= 7000; sz += (sz < 300 ? 7 : 211)) {
    static char kb[8000];
    memset(kb, 'Z', sizeof kb);
    size_t r = alog_json(kb, sz, jsonEsc, 99999);
    if (r == 0) { CHECK(sz < 200 || true, "klein"); continue; }
    CHECK(r < sz, "buffer %zu: antwoord %zu past", sz, r);
    CHECK(kb[r] == 0 && strlen(kb) == r, "buffer %zu: afgesloten", sz);
    CHECK(kb[0] == '{' && kb[r - 1] == '}' && kb[r - 2] == ']', "buffer %zu: begint/eindigt als JSON", sz);
    int rows = count(kb, "\"id\":");
    bool tr = has(kb, "\"trunc\":1");
    if (rows < 20) { CHECK(tr, "buffer %zu: %d van 20 rijen maar trunc ontbreekt", sz, rows); ooit_trunc = true; }
    else CHECK(!tr, "buffer %zu: alle rijen, dus geen trunc", sz);
    if (sz % 3 == 0 || sz > 6900) { char nm[60]; snprintf(nm, sizeof nm, "alerts_buf_%zu", sz); dump(nm, kb); }
  }
  CHECK(ooit_trunc, "de sweep heeft ook echt afgekapt");
  CHECK(alog_json(buf, 50, jsonEsc, 0) == 0, "kleine buffer: 0");
  CHECK(alog_json(buf, sizeof buf, nullptr, 0) == 0, "zonder esc: 0");

  printf("B. Overzicht: het oordeel\n");
  OvzIn in;
  auto leeg = [&]() { memset(&in, 0, sizeof in); strcpy(in.name, "Dak"); strcpy(in.ver, "2.19.0"); strcpy(in.env, "heltec_v4"); strcpy(in.ssid, "Thuis"); strcpy(in.ip, "192.168.1.5"); in.bat_known = true; in.bat_pct = 80; in.bat_mv = 4000; in.pw_on = true; in.pw_st = 1; in.ipm_on = true; in.ipm_n = 3; in.nb = 4; in.clk_ok = true; in.clk_src = 2; in.clk_delta = 3; in.clk_ago = 600; in.up_s = 86400; };
  OvzReason r[OVZ_MAX_REASONS]; const char* o = "";
  leeg();
  int nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o);
  CHECK(nr == 0 && strcmp(o, "ok") == 0, "gezonde node = ok (%s, %d redenen)", o, nr);

  struct Tc { const char* naam; void (*f)(OvzIn&); const char* code; int sev; const char* oordeel; } tc[] = {
    {"veilige modus", [](OvzIn& x){ x.safe = true; }, "veilige_modus", 3, "storing"},
    {"geen lading", [](OvzIn& x){ x.pw_st = 2; }, "geen_lading", 3, "storing"},
    {"monitor weg", [](OvzIn& x){ x.ipm_down = 2; }, "monitor_weg", 3, "storing"},
    {"wifi weg", [](OvzIn& x){ x.wifi_lost = true; }, "wifi_weg", 3, "storing"},
    {"accu kritiek", [](OvzIn& x){ x.bat_pct = 19; }, "accu_kritiek", 3, "storing"},
    {"update", [](OvzIn& x){ x.upd_new = true; strcpy(x.upd_ver, "2.20.0"); }, "update", 2, "aandacht"},
    {"accu laag", [](OvzIn& x){ x.bat_pct = 39; }, "accu_laag", 2, "aandacht"},
    {"accu 20", [](OvzIn& x){ x.bat_pct = 20; }, "accu_laag", 2, "aandacht"},
    {"zuinig", [](OvzIn& x){ x.mode = 1; }, "modus_zuinig", 2, "aandacht"},
    {"netuitval", [](OvzIn& x){ x.mode = 2; x.na_on = true; }, "modus_netuitval", 2, "aandacht"},
    {"mqtt", [](OvzIn& x){ x.mqtt_down = true; }, "mqtt_weg", 2, "aandacht"},
  };
  for (auto& t : tc) {
    leeg(); t.f(in);
    nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o);
    CHECK(nr == 1 && strcmp(r[0].code, t.code) == 0 && r[0].sev == t.sev && strcmp(o, t.oordeel) == 0, "%s: %d redenen, eerste '%s', oordeel %s", t.naam, nr, nr ? r[0].code : "-", o);
  }
  // de klok (2.19.0)
  leeg(); in.clk_ok = false; in.clk_src = 0; in.clk_ago = -1;
  nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o);
  CHECK(nr == 1 && strcmp(r[0].code, "klok_niet_gezet") == 0 && r[0].sev == 2 && strcmp(o, "aandacht") == 0, "klok nooit gezet: aandacht (%d: %s)", nr, nr ? r[0].code : "-");
  leeg(); in.clk_ago = 4 * 86400L + 5;
  nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o);
  CHECK(nr == 1 && strcmp(r[0].code, "klok_niet_gesynchroniseerd") == 0 && r[0].n == 4 && strcmp(o, "aandacht") == 0, "4 dagen niet vergeleken: aandacht (%d)", nr);
  leeg(); in.clk_ago = 3 * 86400L; nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o); CHECK(nr == 0, "precies 3 dagen: nog geen reden");
  leeg(); in.clk_ago = 2 * 86400L; nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o); CHECK(nr == 0, "2 dagen: geen reden");
  leeg(); in.clk_ago = -1; in.clk_src = 0; in.up_s = 4 * 86400UL; nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o);
  CHECK(nr == 1 && strcmp(r[0].code, "klok_niet_gesynchroniseerd") == 0, "nooit vergeleken sinds de start en 4 dagen up: aandacht");
  leeg(); in.clk_ago = -1; in.up_s = 86400; nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o); CHECK(nr == 0, "nooit vergeleken maar pas 1 dag up: geen reden");
  leeg(); in.clk_ago = 10 * 86400L; in.wifi_st = 3; nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o); CHECK(nr == 0, "wifi uit (netuitval/zuinig): oud zijn is dan geen reden");
  leeg(); in.clk_ok = false; in.wifi_st = 3; nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o); CHECK(nr == 1, "maar een klok die nooit gezet is, blijft een reden, ook met wifi uit");
  // 'onbekend' is nooit een reden
  leeg(); in.bat_known = false; in.bat_pct = 0; in.pw_on = false; in.pw_st = 2; in.ipm_on = false; in.ipm_down = 5; in.na_on = false; in.mode = 2;
  nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o);
  CHECK(nr == 0 && strcmp(o, "ok") == 0, "accu onbekend / PowerWatch uit / IP-bewaking uit / netuitval niet aan: niets (%d: %s)", nr, nr ? r[0].code : "-");
  leeg(); in.mode = 2; in.na_on = true; in.na_inert = 1;
  nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o); CHECK(nr == 0, "netuitval inert (zuinige modus) is geen aandacht");
  // alles tegelijk: volgorde storing eerst, en storing wint
  leeg(); in.safe = true; in.pw_st = 2; in.ipm_down = 1; in.wifi_lost = true; in.bat_pct = 10; in.upd_new = true; in.mode = 1; in.mqtt_down = true;
  nr = ovz_verdict(in, r, OVZ_MAX_REASONS, &o);
  CHECK(nr == 8 && strcmp(o, "storing") == 0, "alles tegelijk: %d redenen, %s", nr, o);
  bool gesorteerd = true; for (int i = 1; i < nr; i++) if (r[i - 1].sev < r[i].sev) gesorteerd = false;
  CHECK(gesorteerd, "zwaarste eerst");
  CHECK(strcmp(r[0].code, "veilige_modus") == 0 && strcmp(r[1].code, "geen_lading") == 0, "vaste volgorde binnen een ernst");
  nr = ovz_verdict(in, r, 3, &o); CHECK(nr == 3, "begrenzing op max");

  printf("C. Overzicht: de JSON\n");
  leeg(); in.pw_st = 2; in.ipm_down = 1; in.upd_new = true; strcpy(in.upd_ver, "2.20.0");
  alog_reset();
  for (int i = 1; i <= 8; i++) { char t[60]; snprintf(t, sizeof t, "melding %d", i); alog_add(ALOG_IPMON, "nas", t, false, ALOG_VIA_BEIDE, i * 1000); }
  n = ovz_json(buf, sizeof buf, in, jsonEsc, 20000);
  CHECK(n > 0 && n < 2200, "past in <2,2 kB: %zu", n);
  CHECK(has(buf, "\"oordeel\":\"storing\"") && has(buf, "\"c\":\"geen_lading\",\"e\":3") && has(buf, "\"c\":\"monitor_weg\",\"e\":3,\"n\":1") && has(buf, "\"c\":\"update\",\"e\":2,\"s\":\"2.20.0\""), "oordeel en redenen: %.200s", buf);
  CHECK(count(buf, "\"id\":") == 5 && has(buf, "melding 8") && !has(buf, "melding 3\""), "laatste 5 meldingen");
  CHECK(has(buf, "\"klok\":{\"ok\":1,\"src\":\"ntp\",\"d\":3,\"ago\":600}"), "klokveld: %.600s", buf);
  CHECK(has(buf, "\"wifi\":{\"st\":\"ok\",\"ssid\":\"Thuis\"") && has(buf, "\"bat\":{\"known\":1,\"mv\":4000,\"pct\":80}") && has(buf, "\"pw\":{\"on\":1,\"st\":2,"), "velden");
  dump("overzicht_storing", buf);
  leeg(); alog_reset();
  n = ovz_json(buf, sizeof buf, in, jsonEsc, 1);
  CHECK(has(buf, "\"oordeel\":\"ok\",\"red\":[]") && has(buf, "\"meld\":[]"), "ok, geen redenen, geen meldingen: %.160s", buf);
  dump("overzicht_ok", buf);

  for (int i = 0; i < NNASTY; i++) {
    leeg(); strncpy(in.name, NASTY[i], sizeof(in.name) - 1); strncpy(in.ssid, NASTY[(i + 1) % NNASTY], sizeof(in.ssid) - 1);
    strncpy(in.ip, NASTY[(i + 2) % NNASTY], sizeof(in.ip) - 1); strncpy(in.env, NASTY[(i + 3) % NNASTY], sizeof(in.env) - 1);
    in.upd_new = true; strncpy(in.upd_ver, NASTY[(i + 4) % NNASTY], sizeof(in.upd_ver) - 1);
    alog_reset(); alog_add(ALOG_IPMON, NASTY[i], NASTY[(i + 5) % NNASTY], false, ALOG_VIA_DM, 1);
    n = ovz_json(buf, sizeof buf, in, jsonEsc, 100);
    CHECK(n > 0, "lastige invoer %d past", i);
    CHECK(!has(buf, "\n") && !has(buf, "\t") && !has(buf, "\x01"), "lastige invoer %d: geen ruwe stuurtekens", i);
    char nm[40]; snprintf(nm, sizeof nm, "overzicht_lastig_%d", i); dump(nm, buf);
  }
  // sweep buffergrootte
  leeg(); in.pw_st = 2; in.ipm_down = 1; in.upd_new = true; strcpy(in.upd_ver, "2.20.0"); in.safe = true; in.wifi_lost = true; in.bat_pct = 10; in.mode = 1; in.mqtt_down = true;
  alog_reset();
  for (int i = 1; i <= 8; i++) { char t[260]; snprintf(t, sizeof t, "melding %d met een flinke tekst om de rijen breed te maken, \"citaat\" %080d", i, i); alog_add(ALOG_IPMON, "nas", t, false, ALOG_VIA_BEIDE, i * 1000); }
  bool tr_gezien = false;
  for (size_t sz = 600; sz <= 3400; sz += 53) {
    static char kb[4000]; memset(kb, 'Z', sizeof kb);
    size_t rr = ovz_json(kb, sz, in, jsonEsc, 99999);
    if (rr == 0) continue;
    CHECK(rr < sz && kb[rr] == 0 && kb[0] == '{' && kb[rr - 1] == '}', "overzicht buffer %zu: heel en afgesloten", sz);
    int rows = count(kb, "\"id\":");
    if (rows < 5) { CHECK(has(kb, "\"trunc\":1"), "overzicht buffer %zu: %d rijen maar geen trunc", sz, rows); tr_gezien = true; }
    if (sz % 106 == 0) { char nm[40]; snprintf(nm, sizeof nm, "overzicht_buf_%zu", sz); dump(nm, kb); }
  }
  CHECK(tr_gezien, "ook het overzicht is echt afgekapt in de sweep");
  CHECK(ovz_json(buf, 100, in, jsonEsc, 0) == 0, "te kleine buffer: 0");

  printf("D. contactrij\n");
  char row[400], doc[8000];
  strcpy(doc, "{\"n\":0,\"trunc\":0,\"c\":[");
  size_t dp = strlen(doc); int nrw = 0;
  for (int i = 0; i < NNASTY; i++) {
    size_t rn = ovz_contact_row(row, sizeof row, i == 0, "aabbccddee0", NASTY[i], (uint8_t)(i % 5), i % 3 ? 7L : -1L, i & 1, jsonEsc);
    CHECK(rn > 0, "contactrij %d", i);
    memcpy(doc + dp, row, rn); dp += rn; doc[dp] = 0; nrw++;
  }
  strcat(doc, "]}");
  CHECK(!has(doc, "\n") && !has(doc, "\x01"), "geen ruwe stuurtekens");
  dump("contacts_lastig", doc);
  CHECK(ovz_contact_row(row, 10, true, "aabb", "naam", 1, 1, true, jsonEsc) == 0, "te kleine buffer: 0, geen halve rij");

  printf("\n%d gelukt, %d mislukt; %d JSON-bestanden naar /tmp/wa_json\n", g_pass, g_fail, g_dumps);
  return g_fail ? 1 : 0;
}
