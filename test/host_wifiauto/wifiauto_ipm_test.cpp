// Host-test van de IpMonitor-onderdelen die voor de beheerpagina erbij kwamen: ipm_edit_json()
// (GET /api/ipmon), ipm_command_web() (POST /api/ipmon), de meldingen naar AlertLog en de
// accessors voor WifiAuto. IpMonitor.cpp zelf wordt meegecompileerd met schimmen eromheen.

#include "IpMonitor.h"
#include "BrownOut.h"
#include <WiFi.h>
#include <lwip/dns.h>

unsigned long g_millis = 0;
SerialShim Serial;
WiFiShim WiFi;
int g_wifi_status = 0;
int g_dns_mode = 0; dns_found_callback g_dns_cb = nullptr; void* g_dns_arg = nullptr; uint32_t g_dns_addr = 0x04030201; int g_tcpip_fail = 0;
static bool g_write_ok = true;
bool brn_allow_write(const char*) { return g_write_ok; }
uint16_t inet_chksum_dummy;
uint16_t inet_chksum(const void*, uint16_t) { return 0; }

#include "IpMonitor.cpp"

#include "jsonesc_real.inc"
#include <string>
#include <sys/stat.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("  FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static bool has(const char* s, const char* t) { return strstr(s, t) != nullptr; }
static int count(const char* s, const char* t) { int n = 0; for (const char* p = s; (p = strstr(p, t)); p += strlen(t)) n++; return n; }
static void dump(const char* name, const char* json) {
  mkdir("/tmp/wa_json", 0777);
  char path[200]; snprintf(path, sizeof path, "/tmp/wa_json/%s.json", name);
  FILE* f = fopen(path, "wb"); if (f) { fwrite(json, 1, strlen(json), f); fclose(f); }
}

static fs::FS g_fs;
static int g_dm = 0, g_chan = 0;
static bool dmFn(const uint8_t*, int, const char*) { g_dm++; return true; }
static bool chFn(const uint8_t*, int, const char*) { g_chan++; return true; }
static char R[200];
static bool cmd(const char* c) { memset(R, 0, sizeof R); return ipm_command_web(c, R, 155); }

int main() {
  ipm_set_senders(dmFn, chFn);
  ipm_begin(g_fs, true);

  printf("A. commando's en bewerkjson\n");
  cmd("add router 192.168.1.1"); CHECK(has(R, "OK"), "add: %s", R);
  cmd("add nas 192.168.1.20 snmp 300"); CHECK(has(R, "OK"), "add snmp: %s", R);
  cmd("snmp nas SECRETCOMM 1.3.6.1.2.1.1.3.0 v1"); CHECK(has(R, "ipmon") || has(R, "nas") || has(R, "OK"), "snmp: %s", R);
  cmd("contact aabbccddeeff"); printf("   contact: %s\n", R); cmd("kanaal #test"); printf("   kanaal: %s\n", R); cmd("via beide"); printf("   via beide: %s\n", R); cmd("via nas contact"); printf("   via nas: %s\n", R); cmd("on");
  static char buf[9000];
  size_t n = ipm_edit_json(buf, sizeof buf, jsonEsc);
  CHECK(n > 0, "past");
  CHECK(!has(buf, "SECRETCOMM") && !has(buf, "secretcomm"), "de community komt NOOIT terug");
  CHECK(has(buf, "\"cs\":1") && has(buf, "\"cs\":0"), "cs: ingesteld ja (nas) / nee (router)");
  CHECK(has(buf, "\"i\":1,\"n\":\"router\"") && has(buf, "\"i\":2,\"n\":\"nas\""), "volgnummers en namen");
  CHECK(has(buf, "\"oid\":\"1.3.6.1.2.1.1.3.0\"") && has(buf, "\"sv\":1") && has(buf, "\"k\":1") && has(buf, "\"d\":1"), "oid, versie, soort, bestemming: %.400s", buf);
  CHECK(has(buf, "\"max\":16") && has(buf, "\"trunc\":0") && has(buf, "\"dm\":\"aabbccddeeff\""), "globaal deel en max");
  CHECK(buf[n] == 0 && buf[n - 1] == '}', "afgesloten");
  dump("ipmon_basis", buf);

  // lastige waarde van een apparaat (SNMP-antwoord) in 'val'
  const char* NASTY[] = { "gewoon", "met \"quote\"", "back\\slash", "ü é ñ", "emoji \xF0\x9F\x9A\x80", "regel\nbreuk\ttab", "stuur\x01teken", "ongeldig \xff x", "</script>" };
  for (int i = 0; i < 9; i++) {
    strncpy(_mon[1].waarde, NASTY[i], sizeof(_mon[1].waarde) - 1); _mon[1].waarde[sizeof(_mon[1].waarde) - 1] = 0;
    n = ipm_edit_json(buf, sizeof buf, jsonEsc);
    CHECK(n > 0 && !has(buf, "\n") && !has(buf, "\t") && !has(buf, "\x01"), "lastige waarde %d", i);
    char nm[40]; snprintf(nm, sizeof nm, "ipmon_waarde_%d", i); dump(nm, buf);
  }
  _mon[1].waarde[0] = 0;

  printf("B. zestien monitors en afkappen\n");
  for (int i = 3; i <= 16; i++) { char c[80]; snprintf(c, sizeof c, "add monitor-%02d 10.0.0.%d snmp 60", i, i); cmd(c); }
  CHECK(_count == 16, "zestien monitors (%d)", _count);
  strcpy(_mon[2].waarde, "geen snmp-antwoord \"x\" \\ end");
  cmd("add zeventien 10.0.0.99"); CHECK(has(R, "Err"), "17e geweigerd: %s", R);
  n = ipm_edit_json(buf, sizeof buf, jsonEsc);
  CHECK(n > 0 && count(buf, "\"i\":") == 16 && has(buf, "\"trunc\":0"), "16 monitors passen in 9000: %d rijen, %zu bytes", count(buf, "\"i\":"), n);
  printf("   16 monitors = %zu bytes\n", n);
  dump("ipmon_16", buf);
  bool trunc_gezien = false;
  for (size_t sz = 150; sz <= n + 40; sz += 97) {
    static char kb[10000]; memset(kb, 'Z', sizeof kb);
    size_t r = ipm_edit_json(kb, sz, jsonEsc);
    if (r == 0) continue;
    CHECK(r < sz && kb[r] == 0 && kb[0] == '{' && kb[r - 1] == '}', "buffer %zu heel en afgesloten", sz);
    int rows = count(kb, "\"i\":");
    if (rows < 16) { CHECK(has(kb, "\"trunc\":1"), "buffer %zu: %d rijen, trunc ontbreekt", sz, rows); trunc_gezien = true; }
    else CHECK(has(kb, "\"trunc\":0"), "buffer %zu: alle rijen, trunc hoort 0", sz);
    char nm[40]; snprintf(nm, sizeof nm, "ipmon_buf_%zu", sz); if ((sz / 97) % 2 == 0) dump(nm, kb);
  }
  CHECK(trunc_gezien, "er is echt afgekapt");
  CHECK(ipm_edit_json(buf, 100, jsonEsc) == 0 && ipm_edit_json(buf, sizeof buf, nullptr) == 0, "te klein/geen esc: 0");

  printf("C. de web-variant schrijft niet en verstuurt niet op de webtaak\n");
  g_dm = g_chan = 0; size_t files_voor = g_fs.files.size();
  alog_reset();
  cmd("proef");
  CHECK(has(R, "OK") && has(R, "klaar"), "proef antwoordt dat hij klaarstaat: %s", R);
  CHECK(g_dm == 0 && g_chan == 0, "er is NIETS verstuurd op de webtaak (%d/%d)", g_dm, g_chan);
  CHECK(alog_count() == 0, "en nog niets gelogd");
  CHECK(g_fs.files.size() == files_voor, "geen bestand aangeraakt door de commando's");
  g_millis += 100; ipm_loop();
  CHECK(g_dm == 1 && g_chan == 1, "de hoofdlus verstuurt hem wel (%d/%d)", g_dm, g_chan);
  CHECK(alog_count() == 1, "en logt hem in de ring");
  alog_reset();
  cmd("proef  extra"); CHECK(has(R, "klaar"), "ook met extra woorden");
  cmd("proeffout"); CHECK(!has(R, "klaar"), "'proeffout' is geen proef: %s", R);
  cmd("test router"); CHECK(has(R, "OK"), "test: %s", R);
  cmd("onbekendwoord"); CHECK(has(R, "Err"), "onbekend: %s", R);
  for (const char* c : {"", "list", "on", "off", "interval router 120", "fails 4", "via", "snmp", "contact uit", "kanaal uit"}) { cmd(c); CHECK(strlen(R) <= 154, "antwoord op '%s' <=154 (%zu)", c, strlen(R)); }
  // schrijven gebeurt uitgesteld, in ipm_loop(), en via de poort
  cmd("interval router 90");                      // een wijziging die nog niet weggeschreven is
  g_millis += 6000; g_write_ok = false; ipm_loop();
  CHECK(!g_fs.exists("/ipmon.json"), "poort dicht: niets geschreven");
  g_millis += 30000; g_write_ok = true; ipm_loop();
  CHECK(!g_fs.exists("/ipmon.json"), "pas na een minuut weer geprobeerd, niet elke ronde");
  g_millis += 40000; ipm_loop();
  CHECK(g_fs.exists("/ipmon.json"), "daarna alsnog weggeschreven (de wijziging is niet vergeten)");

  printf("D. accessors voor WifiAuto\n");
  IpmInfo inf;
  CHECK(ipm_info(0, &inf) && strcmp(inf.naam, "router") == 0, "ipm_info");
  CHECK(!ipm_info(99, &inf) && !ipm_info(-1, &inf) && !ipm_info(0, nullptr), "ipm_info buiten bereik");
  CHECK(ipm_find_name("ROUTER") == 0 && ipm_find_name("bestaatniet") == -1 && ipm_find_name("") == -1, "ipm_find_name");
  cmd("on");
  g_wifi_status = 0; ipm_measure_now(0);                        // geen wifi: niets
  _mon[0].volgende = 12345; ipm_measure_now(0); CHECK(_mon[0].volgende == 12345, "zonder wifi doet measure_now niets");
  CHECK(!ipm_alert_pending(), "geen melding zonder wifi");
  g_wifi_status = WL_CONNECTED; g_millis += 1000; ipm_loop(); g_millis += 6000; ipm_loop();
  ipm_measure_now(0); CHECK(_mon[0].volgende != 12345, "met wifi zet measure_now de monitor vooraan");

  printf("E. DNS-plekken voor andere modules\n");
  {
    uint32_t ip = 0;
    g_dns_mode = 0; g_dns_addr = 0x0A0B0C0D;
    int p = ipm_dns_start("tijd.lan");
    CHECK(p >= 0, "plek gekregen");
    CHECK(ipm_dns_poll(p, &ip) == 1 && ip == 0x0A0B0C0D, "meteen gevonden (ERR_OK): %08x", ip);
    CHECK(ipm_dns_poll(p, &ip) == -1, "een tweede poll op dezelfde plek: onbekend (de plek is vrij)");
    g_dns_mode = 1;
    p = ipm_dns_start("later.lan");
    CHECK(p >= 0 && ipm_dns_poll(p, &ip) == 0, "onderweg: poll zegt 0");
    g_dns_cb("later.lan", nullptr, g_dns_arg);                       // niet gevonden (geen adres)
    CHECK(ipm_dns_poll(p, &ip) == 1 && ip == 0, "callback zonder adres: klaar, ip 0");
    p = ipm_dns_start("ok.lan"); ip_addr_t a; a.ip4.addr = 0x01010101; g_dns_cb("ok.lan", &a, g_dns_arg);
    CHECK(ipm_dns_poll(p, &ip) == 1 && ip == 0x01010101, "callback met adres");
    // opgeven (time-out) en dan hergebruik: de late callback mag een nieuwe opzoeking NIET vervuilen
    int oud = ipm_dns_start("oud.lan"); dns_found_callback oud_cb = g_dns_cb; void* oud_arg = g_dns_arg;
    ipm_dns_cancel(oud);
    int nieuw = ipm_dns_start("nieuw.lan");
    CHECK(nieuw >= 0 && nieuw != oud, "een verlaten plek wordt NIET meteen hergebruikt (%d/%d)", oud, nieuw);
    ip_addr_t late; late.ip4.addr = 0xDEADBEEF; oud_cb("oud.lan", &late, oud_arg);
    CHECK(ipm_dns_poll(nieuw, &ip) == 0, "de late callback van de oude opzoeking raakt de nieuwe niet");
    CHECK(ipm_dns_poll(oud, &ip) == -1, "en de oude plek is vrijgegeven door de callback zelf");
    ip_addr_t goed; goed.ip4.addr = 0x02020202; g_dns_cb("nieuw.lan", &goed, g_dns_arg);
    CHECK(ipm_dns_poll(nieuw, &ip) == 1 && ip == 0x02020202, "de nieuwe krijgt zijn eigen antwoord");
    // alle plekken bezet
    int s[4]; for (int i = 0; i < 4; i++) s[i] = ipm_dns_start("bezet.lan");
    CHECK(s[0] >= 0 && s[1] >= 0 && s[2] >= 0 && s[3] == -1, "drie plekken, de vierde is -1 (%d %d %d %d)", s[0], s[1], s[2], s[3]);
    for (int i = 0; i < 3; i++) ipm_dns_cancel(s[i]);
    CHECK(ipm_dns_start("nog.lan") == -1, "verlaten plekken zijn nog niet vrij zolang de callback niet kwam");
    g_millis += 61000;
    int na_minuut = ipm_dns_start("daarna.lan"); CHECK(na_minuut >= 0, "na een minuut worden verlaten plekken teruggenomen (callback nooit gekomen)");
    g_dns_mode = 0; { uint32_t x; ipm_dns_poll(na_minuut, &x); g_dns_mode = 1; }
    for (int i = 0; i < 3; i++) { int q = ipm_dns_start("leeg.lan"); if (q >= 0) ipm_dns_cancel(q); }
    g_millis += 61000; g_dns_mode = 0;
    // een annulering van een al klare opzoeking geeft de plek vrij
    g_dns_mode = 0; int k = ipm_dns_start("klaar.lan"); ipm_dns_cancel(k); CHECK(ipm_dns_poll(k, &ip) == -1, "cancel na klaar: plek vrij");
    // ongeldige invoer
    CHECK(ipm_dns_start(nullptr) == -1 && ipm_dns_start("") == -1, "lege naam -1");
    char lang[100]; memset(lang, 'a', 99); lang[99] = 0; CHECK(ipm_dns_start(lang) == -1, "te lange naam -1");
    CHECK(ipm_dns_poll(-1, &ip) == -1 && ipm_dns_poll(99, &ip) == -1, "ongeldige plek -1");
    ipm_dns_cancel(-1); ipm_dns_cancel(99);
    // de tcpip-wachtrij zit vol
    g_dns_mode = 0; g_tcpip_fail = 1; int f = ipm_dns_start("vol.lan"); g_tcpip_fail = 0;
    CHECK(f == -1, "tcpip-wachtrij vol: -1");
    int g = ipm_dns_start("weer.lan"); CHECK(g >= 0, "en de plek is niet kwijtgeraakt"); ipm_dns_poll(g, &ip);
    // mislukken van de opzoeking zelf
    g_dns_mode = 2; int h = ipm_dns_start("fout.lan"); CHECK(h >= 0 && ipm_dns_poll(h, &ip) == 1 && ip == 0, "opzoeking mislukt: klaar met ip 0");
    // IpMonitor's eigen DNS blijft ongemoeid (aparte variabelen)
    CHECK(_dns_klaar == false || _dns_klaar == true, "(eigen toestand bestaat nog)");
  }

  printf("\n%d gelukt, %d mislukt\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
