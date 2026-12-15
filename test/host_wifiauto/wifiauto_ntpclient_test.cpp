// Host-test van NtpClient.cpp zelf: de toestandsmachine (DNS, UDP, deadlines), het
// schema in samenhang met de hardware-kant, de CLI, het bewaren en laden, en de JSON.
// De socket-aanroepen zijn vervangen door een nagebootst netwerk; DNS door een
// nagebootste IpMonitor. Echte UDP en echte DNS zitten hier NIET in.

#include "IpMonitor.h"
#include "BrownOut.h"
#include <WiFi.h>
#include <deque>
#include <set>
#include <string>
#include <vector>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <esp_system.h>

unsigned long g_millis = 0;
SerialShim Serial;
WiFiShim WiFi;
int g_wifi_status = 0;
static bool g_write_ok = true;
bool brn_allow_write(const char*) { return g_write_ok; }

// ---- nagebootst netwerk
struct Pak { uint32_t van; std::string data; };
static std::deque<Pak> g_inbox;
static std::vector<std::string> g_sent; static std::vector<uint32_t> g_sent_to; static std::vector<int> g_sent_port;
static std::vector<int> g_fds; static bool g_sock_fail = false;
/* Een echte (lege) bestandsbeschrijver, zodat het echte close() in NtpClient.cpp erop werkt en we
 * kunnen zien of hij dicht is gegaan. */
static int t_socket(int, int, int) { if (g_sock_fail) return -1; int fd = open("/dev/null", O_RDONLY); g_fds.push_back(fd); return fd; }
static int socks_open() { std::set<int> uniek(g_fds.begin(), g_fds.end()); int n = 0; for (int fd : uniek) if (fcntl(fd, F_GETFD) != -1) n++; return n; }   // fd-nummers worden hergebruikt: uniek tellen
static long t_sendto(int, const void* b, size_t n, int, const struct sockaddr* a, socklen_t) {
  const struct sockaddr_in* in = (const struct sockaddr_in*)a;
  g_sent.push_back(std::string((const char*)b, n)); g_sent_to.push_back(in->sin_addr.s_addr); g_sent_port.push_back(ntohs(in->sin_port)); return (long)n;
}
static long t_recvfrom(int, void* b, size_t n, int, struct sockaddr* from, socklen_t* fl) {
  if (g_inbox.empty()) return -1;
  Pak p = g_inbox.front(); g_inbox.pop_front();
  struct sockaddr_in* in = (struct sockaddr_in*)from; memset(in, 0, sizeof(*in)); in->sin_addr.s_addr = p.van; if (fl) *fl = sizeof(*in);
  size_t k = p.data.size() < n ? p.data.size() : n; memcpy(b, p.data.data(), k); return (long)k;
}
static int t_fcntl(int, int, ...) { return 0; }

// ---- nagebootste DNS (IpMonitor)
static int g_dns_plek_next = 0; static int g_dns_polls_left = 3; static uint32_t g_dns_ip = 0x05060708; static int g_dns_cancels = 0, g_dns_starts = 0; static bool g_dns_nospace = false;
static std::string g_dns_last;
int ipm_dns_start(const char* naam) { if (g_dns_nospace) return -1; g_dns_starts++; g_dns_last = naam; g_dns_polls_left = 3; return g_dns_plek_next++ % 3; }
int ipm_dns_poll(int plek, uint32_t* ip) { if (plek < 0) return -1; if (g_dns_polls_left-- > 0) return 0; *ip = g_dns_ip; return 1; }
void ipm_dns_cancel(int) { g_dns_cancels++; }

#define socket t_socket
#define sendto t_sendto
#define recvfrom t_recvfrom
#define fcntl t_fcntl
#include "NtpClient.cpp"
#undef socket
#undef sendto
#undef recvfrom
#undef fcntl

#include "jsonesc_real.inc"
#include <sys/stat.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("  FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static bool has(const char* s, const char* t) { return strstr(s, t) != nullptr; }
static void dump(const char* name, const char* json) {
  mkdir("/tmp/wa_json", 0777);
  char path[200]; snprintf(path, sizeof path, "/tmp/wa_json/%s.json", name);
  FILE* f = fopen(path, "wb"); if (f) { fwrite(json, 1, strlen(json), f); fclose(f); }
}

static fs::FS g_fs;
static uint32_t g_clock = 1780300000UL;           // onze nagebootste klok (net na de ondergrens)
static int g_apply_calls = 0; static uint32_t g_apply_last = 0; static int g_apply_force = -1;
static int applyFn(uint32_t epoch, long* delta) {
  g_apply_calls++; g_apply_last = epoch;
  ClkRes r = clkDecide(g_clock, epoch, true, true);
  if (g_apply_force >= 0) r = (ClkRes)g_apply_force;
  *delta = (long)((int64_t)epoch - (int64_t)g_clock);
  if (r == CLK_GEZET_KOUD || r == CLK_BIJGEZET) g_clock = epoch;
  return r;
}

static bool g_up = false, g_inert = false;
static void run(unsigned long ms, unsigned long step = 100) { for (unsigned long t = 0; t < ms; t += step) { g_millis += step; NtpHostObs o; o.wifi_up = g_up; o.inert = g_inert; ntp_loop(o); } }
static void reply_to_last(uint32_t from_ip, uint32_t unix_t, uint8_t li = 0, uint8_t vn = 4, uint8_t mode = 4, uint8_t strat = 2, bool goede_origin = true) {
  const std::string& q = g_sent.back();
  uint8_t r[48] = {0};
  r[0] = (uint8_t)((li << 6) | (vn << 3) | mode); r[1] = strat;
  if (goede_origin) memcpy(r + 24, q.data() + 40, 8);                    // de server herhaalt ons zendtijdstip
  uint32_t ntp = (uint32_t)((uint64_t)unix_t + NTP_UNIX_DELTA);
  for (int i = 0; i < 4; i++) r[40 + i] = (uint8_t)(ntp >> (24 - 8 * i));
  r[44] = 0x40;
  g_inbox.push_back({ from_ip, std::string((const char*)r, 48) });
}
static char R[200];
static bool cmd(const char* c) { memset(R, 0, sizeof R); return ntp_command(c, R, 155); }
static void reset_net() { g_inbox.clear(); g_sent.clear(); g_sent_to.clear(); g_sent_port.clear(); }
static void reboot(bool armed = true) {                // een herstart: alles in RAM weg, het bestand blijft
  afbreken();
  _last_kind = 0; _last_at = 0; _ok_at = 0; _n_set = _n_eq = _n_ahead = _n_bad = _n_fail = 0; _dirty = false;
  ntp_begin(g_fs, armed);
}

int main() {
  ntp_set_apply(applyFn);
  const uint32_t SRV = 0x01020304;                       // 4.3.2.1 in netwerkvolgorde (alleen gelijkheid telt)
  ntp_begin(g_fs, true);

  printf("A. standaard en CLI\n");
  CHECK(_cfg.on && _cfg.iv_h == 24 && !_cfg.gw && strcmp(_srv, "pool.ntp.org") == 0, "standaard: aan, pool.ntp.org, 24 u, geen gateway");
  cmd(""); CHECK(strlen(R) <= 154 && has(R, "pool.ntp.org") && has(R, "nog geen poging"), "status: %s", R);
  cmd("server 192.168.1.5"); CHECK(has(R, "OK") && strcmp(_srv, "192.168.1.5") == 0, "ip als server: %s", R);
  cmd("server tijd.thuis.lan"); CHECK(has(R, "OK") && strcmp(_srv, "tijd.thuis.lan") == 0, "hostnaam");
  for (const char* bad : {"server a\"b", "server a b.c", "server .punt", "server -streep", "server a;b", "server a/b", "server ::1", "server 123456789012345678901234567890123456789012", "server ä.nl"}) {
    char before[NTP_SRV_MAX]; strcpy(before, _srv); cmd(bad);
    CHECK(has(R, "Err") && strcmp(_srv, before) == 0, "ongeldige server '%s' geweigerd en niets veranderd: %s", bad, R);
  }
  cmd("server standaard"); CHECK(strcmp(_srv, "pool.ntp.org") == 0, "terug naar standaard");
  cmd("interval 0"); CHECK(has(R, "OK") && _cfg.iv_h == 0, "interval 0"); cmd("interval 168"); CHECK(_cfg.iv_h == 168, "168"); cmd("interval 169"); CHECK(has(R, "Err") && _cfg.iv_h == 168, "169 geweigerd");
  cmd("interval -1"); CHECK(has(R, "Err"), "-1 geweigerd"); cmd("interval x"); CHECK(has(R, "Err"), "x geweigerd"); cmd("interval 24"); CHECK(_cfg.iv_h == 24, "24");
  cmd("gateway aan"); CHECK(_cfg.gw, "gateway aan"); cmd("gateway uit"); CHECK(!_cfg.gw, "uit"); cmd("gateway misschien"); CHECK(has(R, "Err"), "gateway onzin");
  cmd("nu"); CHECK(has(R, "Err") && has(R, "wifi"), "nu zonder wifi: %s", R);
  cmd("uit"); CHECK(!_cfg.on && has(R, "OK"), "uit"); cmd("nu"); CHECK(has(R, "Err"), "nu terwijl uit"); cmd("aan"); CHECK(_cfg.on, "aan");
  cmd("onzin"); CHECK(has(R, "Err") && strlen(R) <= 154, "onbekend: %s", R);
  for (const char* c : {"", "status", "server", "interval", "gateway", "nu", "uit", "aan"}) { cmd(c); CHECK(strlen(R) <= 154, "antwoord op '%s' <=154 (%zu)", c, strlen(R)); }
  char lang[200]; memset(lang, 'a', 199); lang[199] = 0; char c2[260]; snprintf(c2, sizeof c2, "server %s", lang); cmd(c2); CHECK(has(R, "Err"), "te lange opdracht");
  cmd("aan");

  printf("B. een geslaagde poging (IP-adres)\n");
  reboot(); cmd("server 4.3.2.1"); cmd("interval 24");
  reset_net(); g_apply_calls = 0; g_up = false; run(3000);
  CHECK(g_sent.empty(), "zonder wifi niets verstuurd");
  g_up = true; run(4000); CHECK(g_sent.empty(), "binnen de rusttijd van 5 s niets");
  run(2000);
  CHECK(g_sent.size() == 1 && g_sent[0].size() == 48 && g_sent_port[0] == 123 && g_sent_to[0] == SRV, "na de rusttijd: een vraag van 48 bytes naar poort 123 (%zu)", g_sent.size());
  CHECK((uint8_t)g_sent[0][0] == 0x23, "LI0 VN4 modus3");
  CHECK(socks_open() == 1, "een socket open");
  uint32_t nu_t = g_clock + 600;
  reply_to_last(SRV, nu_t);
  run(300);
  CHECK(g_apply_calls == 1 && g_apply_last == nu_t, "tijd doorgegeven aan de klokregel (%d, %u)", g_apply_calls, g_apply_last);
  CHECK(g_clock == nu_t, "klok vooruit gezet");
  CHECK(_n_set == 1 && _n_fail == 0 && _last_kind == 1 && _last_res == CLK_BIJGEZET, "teller gezet=1, uitslag bijgezet");
  CHECK(socks_open() == 0, "socket weer dicht");
  cmd(""); CHECK(has(R, "klok bijgezet") && has(R, "gezet 1") && strlen(R) <= 154, "status: %s", R);
  size_t verstuurd = g_sent.size(); run(3600000UL, 1000);
  CHECK(g_sent.size() == verstuurd, "daarna een uur lang niets meer");
  run(23UL * 3600000UL, 1000);
  CHECK(g_sent.size() == verstuurd + 1, "na 24 u de volgende (%zu)", g_sent.size());
  reply_to_last(SRV, g_clock + 3);
  run(300);
  CHECK(_n_eq == 1 && _last_res == CLK_GELIJK, "een verschil van 3 s: stond al gelijk");

  printf("C. antwoorden die NIET mogen tellen\n");
  struct { const char* n; uint32_t from; uint8_t li, vn, mode, strat; bool origin; bool sluit; } bad[] = {
    {"verkeerde server", SRV + 1, 0, 4, 4, 2, true, false}, {"verkeerde originate", SRV, 0, 4, 4, 2, false, false},
    {"kiss-of-death", SRV, 0, 4, 4, 0, true, true}, {"onsynchroon (LI 3)", SRV, 3, 4, 4, 2, true, true},
    {"stratum 16", SRV, 0, 4, 4, 16, true, true}, {"verkeerde modus", SRV, 0, 4, 3, 2, true, true}, {"versie 2", SRV, 0, 2, 4, 2, true, true},
  };
  for (auto& b : bad) {
    reboot(); cmd("server 4.3.2.1"); reset_net(); g_apply_calls = 0; g_up = false; run(500); g_up = true; run(6000);
    CHECK(g_sent.size() == 1, "%s: vraag verstuurd", b.n);
    uint32_t clk0 = g_clock;
    reply_to_last(b.from, g_clock + 1000, b.li, b.vn, b.mode, b.strat, b.origin);
    run(400);
    CHECK(g_apply_calls == 0 && g_clock == clk0, "%s: klok NIET aangeraakt", b.n);
    if (b.sluit) CHECK(_n_fail == 1 && _ph == NP_IDLE, "%s: server afgewezen, geteld als mislukt", b.n);
    else CHECK(_ph == NP_WACHT && _n_fail == 0, "%s: genegeerd, we wachten verder", b.n);
    g_up = false; run(300);
  }
  // afgekapt pakket: genegeerd, daarna time-out
  reboot(); cmd("server 4.3.2.1"); reset_net(); g_apply_calls = 0; g_up = true; run(6000);
  g_inbox.push_back({ SRV, std::string(20, 'x') }); run(500);
  CHECK(g_apply_calls == 0 && _ph == NP_WACHT, "afgekapt pakket genegeerd");
  run(3000); CHECK(_n_fail == 1 && g_apply_calls == 0 && socks_open() == 0, "en na 3 s time-out: mislukt, socket dicht");

  printf("D. mislukken, wachttijden en herstel\n");
  reboot(); cmd("server 4.3.2.1"); cmd("interval 24"); reset_net(); g_up = true; g_millis += 10; run(6000);
  unsigned long t0 = g_millis; size_t s0 = g_sent.size();
  CHECK(s0 == 1, "poging 1");
  run(3200); CHECK(_n_fail == 1 && _sch.fails == 1, "poging 1 time-out");
  run(50000); CHECK(g_sent.size() == 1, "binnen de minuut niets");
  run(11000); CHECK(g_sent.size() == 2, "na 1 min poging 2 (%zu)", g_sent.size());
  run(3200); run(4UL * 60000UL); CHECK(g_sent.size() == 2, "binnen 5 min niets");
  run(70000); CHECK(g_sent.size() == 3, "na 5 min poging 3 (%zu)", g_sent.size());
  run(3200); run(29UL * 60000UL); CHECK(g_sent.size() == 3, "binnen 30 min niets");
  run(120000); CHECK(g_sent.size() == 4, "na 30 min poging 4 (%zu)", g_sent.size());
  run(3200); run(60UL * 60000UL); CHECK(g_sent.size() == 4, "na vier pogingen wachten op het interval");
  run(22UL * 3600000UL); CHECK(g_sent.size() == 4, "nog geen periodieke poging na 23 u");
  for (int i = 0; i < 1500000 && g_sent.size() == 4; i++) run(100);
  CHECK(g_sent.size() == 5, "de periodieke poging komt na 24 u (%zu)", g_sent.size());
  (void)t0;
  reply_to_last(SRV, g_clock + 50); run(300); CHECK(_ok_at != 0 && _sch.fails == 0, "een antwoord herstelt");

  printf("E. wifi weg, veilige modus, uit\n");
  reboot(); cmd("server 4.3.2.1"); reset_net(); g_up = true; run(6000);
  CHECK(g_sent.size() == 1 && socks_open() == 1, "poging loopt (%zu verstuurd, %d sockets, ph=%d)", g_sent.size(), socks_open(), (int)_ph);
  g_up = false; run(300);
  CHECK(socks_open() == 0 && _ph == NP_IDLE && _n_fail == 0, "wifi weg tijdens een poging: afgebroken, GEEN mislukking, socket dicht");
  g_up = true; run(6000); CHECK(g_sent.size() == 2, "volgende verbinding: opnieuw");
  g_inert = true; run(300); CHECK(socks_open() == 0 && _n_fail == 0, "veilige modus breekt af");
  reset_net(); run(3600000UL, 1000); CHECK(g_sent.empty(), "veilige modus: nooit een vraag"); g_inert = false;
  reboot(false); reset_net(); g_up = true; run(60000, 500); CHECK(g_sent.empty(), "ntp_begin(armed=false): niets doen");
  reboot(); cmd("uit"); reset_net(); g_up = true; run(60000, 500); CHECK(g_sent.empty(), "uit: niets"); cmd("aan"); run(8000); CHECK(g_sent.size() == 1, "weer aan: poging");
  g_up = false; run(500);

  printf("F. hostnaam via DNS, time-out en gateway als terugval\n");
  reboot(); cmd("server tijd.lan"); reset_net(); g_dns_starts = 0; g_dns_cancels = 0; g_dns_ip = 0x04030201; g_dns_polls_left = 3; g_up = true; run(5200);
  CHECK(g_dns_starts == 1 && g_dns_last == "tijd.lan" && _ph == NP_DNS, "DNS gestart (%d)", g_dns_starts);
  run(600); CHECK(g_sent.size() == 1 && g_sent_to[0] == 0x04030201, "adres gevonden, vraag verstuurd");
  reply_to_last(0x04030201, g_clock + 100); run(300); CHECK(_n_set >= 1 || _n_eq >= 1, "en beantwoord");
  g_up = false; run(300);
  // DNS gaf niets
  reboot(); cmd("server weg.lan"); cmd("gateway uit"); reset_net(); g_dns_ip = 0; g_up = true; run(6500);
  CHECK(_n_fail == 1 && g_sent.empty(), "naam bestaat niet: mislukt, niets verstuurd");
  // DNS hangt: time-out na 8 s en de plek wordt opgegeven
  reboot(); cmd("server hangt.lan"); reset_net(); g_dns_cancels = 0; g_dns_ip = 1; g_up = true; run(5200); g_dns_polls_left = 100000;
  run(7000); CHECK(_ph == NP_DNS, "nog binnen 8 s");
  run(2500); CHECK(_n_fail == 1 && g_dns_cancels >= 1 && _ph == NP_IDLE, "na 8 s opgegeven en geannuleerd (%d)", g_dns_cancels);
  g_up = false; run(300);
  // geen DNS-plek vrij
  reboot(); cmd("server vol.lan"); g_dns_nospace = true; reset_net(); g_up = true; run(6500); g_dns_nospace = false; CHECK(_n_fail == 1, "geen DNS-plek: mislukt, geen crash");
  g_up = false; run(300);
  // gateway als tweede server
  reboot(); cmd("server weg.lan"); cmd("gateway aan"); reset_net(); g_dns_ip = 0; g_up = true; run(6500);
  CHECK(g_sent.size() == 1 && g_sent_to[0] == 0x0100A8C0, "primaire server faalt -> de gateway wordt gevraagd");
  reply_to_last(0x0100A8C0, g_clock + 60); run(300); CHECK(g_apply_calls > 0 && _last_kind == 1, "en de gateway mag antwoorden");
  g_up = false; run(300);
  reboot(); cmd("server 4.3.2.1"); cmd("gateway aan"); reset_net(); g_up = true; run(6000); run(3200);
  CHECK(g_sent.size() == 2 && g_sent_to[1] == 0x0100A8C0 && _n_fail == 0, "time-out van de eerste -> de gateway");
  run(3200); CHECK(_n_fail == 1, "beide stil: een mislukte poging (geen twee)");
  g_up = false; run(300);
  reboot(); cmd("server 4.3.2.1"); g_sock_fail = true; reset_net(); g_up = true; run(6500); g_sock_fail = false; CHECK(_n_fail == 1, "geen socket: mislukt, geen crash"); g_up = false; run(300);

  printf("G. de klokregel weigert: de uitslag telt apart\n");
  reboot(); cmd("server 4.3.2.1"); reset_net(); g_apply_force = CLK_BUITEN; g_up = true; run(6000);
  reply_to_last(SRV, g_clock + 10); run(300);
  CHECK(_n_bad == 1 && _sch.fails == 1 && _last_res == CLK_BUITEN, "buiten het venster: bad=1 en een nieuwe poging gepland");
  g_up = false; run(300); g_apply_force = CLK_VOOR;
  reboot(); cmd("server 4.3.2.1"); reset_net(); g_up = true; run(6000); reply_to_last(SRV, g_clock - 100); run(300);
  CHECK(_n_ahead == 1 && _sch.fails == 0 && _ok_at != 0, "onze klok loopt voor: geteld als voor, GEEN mislukking");
  g_apply_force = -1; g_up = false; run(300);
  // het echte klokgedrag met de echte regel: een tijd uit het verleden zet niets terug
  reboot(); cmd("server 4.3.2.1"); reset_net(); uint32_t klok0 = g_clock; g_up = true; run(6000);
  reply_to_last(SRV, klok0 - 7200); run(300);
  CHECK(g_clock == klok0 && _n_ahead == 1, "NTP zegt twee uur eerder: klok blijft staan");
  g_up = false; run(300);

  printf("H. bewaren en laden\n");
  g_fs.files.clear(); reboot();
  cmd("server tijd.lan"); cmd("interval 12"); cmd("gateway aan"); cmd("uit");
  CHECK(!g_fs.exists("/ntp.json"), "commando's schrijven niet zelf");
  g_millis += 3000; { NtpHostObs o = {false, false}; ntp_loop(o); }
  CHECK(g_fs.exists("/ntp.json"), "uitgesteld bewaard");
  std::string bewaard = g_fs.files["/ntp.json"]; printf("   %s", bewaard.c_str());
  CHECK(bewaard.find(",\"on\":0}") != std::string::npos, "'on' is het LAATSTE veld");
  reboot(); CHECK(!_cfg.on && _cfg.iv_h == 12 && _cfg.gw && strcmp(_srv, "tijd.lan") == 0, "roundtrip");
  struct { const char* n; std::string s; } kapot[] = {
    {"afgebroken voor on", bewaard.substr(0, bewaard.find(",\"on\"")) }, {"leeg", ""}, {"rommel", "\x01 niet json"},
    {"geen versie", "{\"srv\":\"x.nl\",\"iv\":1,\"gw\":0,\"on\":0}"}, {"interval 169", "{\"v\":1,\"srv\":\"x.nl\",\"iv\":169,\"gw\":0,\"on\":0}"},
    {"naam met aanhalingsteken", "{\"v\":1,\"srv\":\"a\\\"b\",\"iv\":1,\"gw\":0,\"on\":0}"}, {"naam ontbreekt", "{\"v\":1,\"iv\":1,\"gw\":0,\"on\":0}"},
    {"lege naam", "{\"v\":1,\"srv\":\"\",\"iv\":1,\"gw\":0,\"on\":0}"}, {"on=2", "{\"v\":1,\"srv\":\"x.nl\",\"iv\":1,\"gw\":0,\"on\":2}"},
  };
  for (auto& k : kapot) {
    g_fs.files["/ntp.json"] = k.s; reboot();
    CHECK(_cfg.on && _cfg.iv_h == 24 && !_cfg.gw && strcmp(_srv, "pool.ntp.org") == 0, "'%s': standaard", k.n);
  }
  g_fs.files.clear(); reboot(); CHECK(_cfg.on && strcmp(_srv, "pool.ntp.org") == 0, "ontbrekend bestand: standaard");
  cmd("interval 6"); g_write_ok = false; g_millis += 3000; { NtpHostObs o = {false, false}; ntp_loop(o); }
  CHECK(!g_fs.exists("/ntp.json") && _dirty, "poort dicht: niet geschreven, dirty blijft");
  g_millis += 30000; g_write_ok = true; { NtpHostObs o = {false, false}; ntp_loop(o); }
  CHECK(!g_fs.exists("/ntp.json"), "binnen een minuut niet opnieuw geprobeerd");
  g_millis += 40000; { NtpHostObs o = {false, false}; ntp_loop(o); }
  CHECK(g_fs.exists("/ntp.json") && !_dirty, "daarna alsnog bewaard");

  printf("I. JSON\n");
  reboot(); cmd("server tijd.lan");
  static char buf[2000];
  size_t n = ntp_json(buf, sizeof buf, jsonEsc, true, g_clock);
  CHECK(n > 0 && has(buf, "\"srv\":\"tijd.lan\"") && has(buf, "\"clk\":{\"ok\":1") && has(buf, "\"n\":{\"set\":0"), "json: %.200s", buf);
  dump("ntp_basis", buf);
  g_up = true; reset_net(); cmd("server 4.3.2.1"); run(6000); reply_to_last(SRV, g_clock + 900); run(300);
  n = ntp_json(buf, sizeof buf, jsonEsc, true, g_clock); CHECK(has(buf, "\"res\":\"klok bijgezet\"") && has(buf, "\"delta\":900"), "na een poging: %.300s", buf);
  dump("ntp_na_poging", buf);
  g_up = false; run(300); g_inbox.clear();
  CHECK(ntp_json(buf, 100, jsonEsc, true, 0) == 0 && ntp_json(buf, sizeof buf, nullptr, true, 0) == 0, "te klein/geen esc");
  for (size_t sz = 400; sz < 700; sz += 23) { static char kb[800]; memset(kb, 'Z', sizeof kb); size_t r = ntp_json(kb, sz, jsonEsc, false, 0); if (r) CHECK(r < sz && kb[r] == 0 && kb[r - 1] == '}', "buffer %zu", sz); }

  printf("\n%d gelukt, %d mislukt\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
