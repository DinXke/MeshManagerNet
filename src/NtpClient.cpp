#include "NtpClient.h"
#include "IpMonitor.h"
#include "BrownOut.h"

#include <WiFi.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <esp_system.h>

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define NTP_FILE          "/ntp.json"
#define NTP_SAVE_DELAY_MS 1500UL
#define NTP_SAVE_RETRY_MS 60000UL
#define NTP_DNS_TIMEOUT   8000UL
#define NTP_UDP_TIMEOUT   3000UL

static fs::FS* _fs = nullptr;
static bool    _begonnen = false;
static bool    _armed = true;
static NtpCfg  _cfg = { true, 24, false };
static char    _srv[NTP_SRV_MAX] = NTP_SRV_DEFAULT;
static NtpSched _sch;
static NtpApplyFn _apply = nullptr;
static bool    _wifi_up = false;

static bool          _dirty = false;
static unsigned long _save_due = 0;

enum Ph { NP_IDLE = 0, NP_DNS = 1, NP_WACHT = 2 };
static Ph       _ph = NP_IDLE;
static int      _idx = 0;              // 0 = de ingestelde server, 1 = de gateway
static int      _plek = -1;            // DNS-plek
static uint32_t _ip = 0;               // IPv4 in netwerkvolgorde
static int      _sock = -1;
static uint32_t _oh = 0, _ol = 0;      // wat we als zendtijdstip stuurden
static unsigned long _deadline = 0;
static uint8_t  _why = 0;              // reden van de laatste mislukking van een server in deze poging

/* Waarom een server niets opleverde. De cijfers zijn vast: ze gaan als code naar de pagina. */
enum { NF_NONE = 0, NF_DNS = 1, NF_TIMEOUT = 2, NF_AFGEWEZEN = 3, NF_SOCKET = 4, NF_GEENGW = 5 };
static SntpRes _parse_why = SNTP_OK;

// De laatste uitslag
static unsigned long _last_at = 0;      // millis; 0 = nog niets
static int8_t   _last_kind = 0;         // 0 niets, 1 antwoord (zie _last_res), 2 mislukt (zie _why)
static int      _last_res = -1;         // ClkRes
static long     _last_delta = 0;
static unsigned long _ok_at = 0;        // laatste geslaagde uitwisseling
static uint32_t _n_set = 0, _n_eq = 0, _n_ahead = 0, _n_bad = 0, _n_fail = 0;

static bool passed(unsigned long t) { return (long)(millis() - t) >= 0; }
static void markDirty() { _dirty = true; _save_due = millis() + NTP_SAVE_DELAY_MS; if (_save_due == 0) _save_due = 1; }

/* Wat een servernaam mag bevatten: letters, cijfers, punt en streepje. Hij komt
 * in het bestand, in de JSON en in een DNS-vraag; wat daar iets anders zou
 * betekenen, is er niet in te krijgen. Geen ':' (alleen IPv4). */
static bool srvOk(const char* s) {
  if (s == nullptr || *s == 0 || strlen(s) >= NTP_SRV_MAX) return false;
  if (s[0] == '.' || s[0] == '-') return false;
  for (const char* p = s; *p; p++) {
    char c = *p;
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
    if (!ok) return false;
  }
  return true;
}

// ------------------------------------------------------------------- opslag

static void ntpSave() {
  if (_fs == nullptr) return;
  fs::File f = _fs->open(NTP_FILE, "w");
  if (!f) return;
  /* "on" als LAATSTE veld, in beide standen: een bestand dat halverwege afbreekt
   * heeft dan geen 'on' en geldt niet -- het wordt de standaard. Hier betekent dat
   * 'aan' (zie ntpLoad), want de standaard is aan en een klok die vooruit wordt
   * gezet is de veilige kant. */
  f.printf("{\"v\":1,\"srv\":\"%s\",\"iv\":%u,\"gw\":%u,\"on\":%u}\n", _srv, (unsigned)_cfg.iv_h,
           _cfg.gw ? 1u : 0u, _cfg.on ? 1u : 0u);
  f.close();
}

static const char* jveld(const char* p, const char* eind, const char* sleutel) {
  size_t n = strlen(sleutel);
  for (const char* q = p; q + n + 3 <= eind; q++) {
    if (*q != '"') continue;
    if (memcmp(q + 1, sleutel, n) != 0 || q[1 + n] != '"') continue;
    const char* r = q + 2 + n;
    while (r < eind && (*r == ' ' || *r == ':')) r++;
    return r;
  }
  return nullptr;
}

static bool jnum(const char* p, const char* eind, const char* sleutel, long* uit) {
  const char* r = jveld(p, eind, sleutel);
  if (r == nullptr || r >= eind) return false;
  char* e = nullptr;
  long v = strtol(r, &e, 10);
  if (e == r) return false;
  *uit = v;
  return true;
}

/* Ontbreekt het bestand, of is er iets niet in orde (veld mist, buiten bereik, de
 * naam ongeldig): de standaard. Nooit een half gelezen instelling. */
static void ntpLoad() {
  _cfg.on = true; _cfg.iv_h = 24; _cfg.gw = false;
  strcpy(_srv, NTP_SRV_DEFAULT);
  if (_fs == nullptr || !_fs->exists(NTP_FILE)) return;
  fs::File f = _fs->open(NTP_FILE, "r");
  if (!f) return;
  size_t n = f.size();
  if (n == 0 || n > 512) { f.close(); return; }
  char* buf = (char*)malloc(n + 1);
  if (buf == nullptr) { f.close(); return; }
  size_t g = f.read((uint8_t*)buf, n);
  buf[g] = 0;
  f.close();
  const char* eind = buf + g;
  bool ok = true;
  long v = 0;
  char srv[NTP_SRV_MAX];
  if (!(jnum(buf, eind, "v", &v) && v == 1)) ok = false;
  const char* s = jveld(buf, eind, "srv");
  if (ok && s != nullptr && s < eind && *s == '"') {
    s++;
    size_t k = 0;
    while (s < eind && *s != '"' && k + 1 < sizeof(srv)) srv[k++] = *s++;
    srv[k] = 0;
    if (s >= eind || *s != '"' || !srvOk(srv)) ok = false;
  } else ok = false;
  NtpCfg c = { true, 24, false };
  if (ok && jnum(buf, eind, "iv", &v) && v >= 0 && v <= NTP_IV_MAX_H) c.iv_h = (uint16_t)v; else ok = false;
  if (ok && jnum(buf, eind, "gw", &v) && (v == 0 || v == 1)) c.gw = (v == 1); else ok = false;
  if (ok && jnum(buf, eind, "on", &v) && (v == 0 || v == 1)) c.on = (v == 1); else ok = false;
  free(buf);
  if (!ok) { Serial.println("NtpClient: bestand ongeldig, standaardwaarden"); return; }
  _cfg = c;
  strcpy(_srv, srv);
}

// --------------------------------------------------------------- de poging

static void sockClose() { if (_sock >= 0) { close(_sock); _sock = -1; } }

static void afbreken() {
  sockClose();
  if (_plek >= 0) { ipm_dns_cancel(_plek); _plek = -1; }
  _ph = NP_IDLE;
}

static void tryServer();

static void finishFail() {
  afbreken();
  _n_fail++;
  _last_kind = 2; _last_at = millis(); _last_res = -1; _last_delta = 0;
  ntpSchedDone(_cfg, _sch, (uint32_t)millis(), false);
  Serial.printf("NtpClient: geen tijd gekregen (reden %u)\n", (unsigned)_why);
}

static void finishOk(uint32_t epoch) {
  afbreken();
  long delta = 0;
  int res = _apply ? _apply(epoch, &delta) : CLK_GEEN_MESH;
  _last_kind = 1; _last_at = millis(); _last_res = res; _last_delta = delta;
  bool bruikbaar = true;
  switch (res) {
    case CLK_GEZET_KOUD: case CLK_BIJGEZET: _n_set++; break;
    case CLK_GELIJK: _n_eq++; break;
    case CLK_VOOR:   _n_ahead++; break;
    case CLK_BUITEN: _n_bad++; bruikbaar = false; break;
    default:         _n_fail++; bruikbaar = false; break;
  }
  if (bruikbaar) _ok_at = millis();
  ntpSchedDone(_cfg, _sch, (uint32_t)millis(), bruikbaar);
  Serial.printf("NtpClient: tijd %lu (%+ld s): %d\n", (unsigned long)epoch, delta, res);
}

static void serverFailed(uint8_t why) {
  _why = why;
  _idx++;
  tryServer();
}

static void sendUdp(uint32_t ip) {
  sockClose();
  _sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (_sock < 0) { serverFailed(NF_SOCKET); return; }
  int fl = fcntl(_sock, F_GETFL, 0);
  if (fl < 0 || fcntl(_sock, F_SETFL, fl | O_NONBLOCK) != 0) { serverFailed(NF_SOCKET); return; }
  _ip = ip;
  _oh = esp_random(); _ol = esp_random();
  uint8_t pak[SNTP_LEN];
  sntpBuild(pak, _oh, _ol);
  struct sockaddr_in naar;
  memset(&naar, 0, sizeof(naar));
  naar.sin_family = AF_INET;
  naar.sin_addr.s_addr = ip;
  naar.sin_port = htons(SNTP_PORT);
  if (sendto(_sock, pak, sizeof(pak), 0, (struct sockaddr*)&naar, sizeof(naar)) != (int)sizeof(pak)) { serverFailed(NF_SOCKET); return; }
  _deadline = millis() + NTP_UDP_TIMEOUT;
  _ph = NP_WACHT;
}

/* Kiest de volgende server: 0 = de ingestelde, 1 = de gateway (als dat aan staat). */
static void tryServer() {
  sockClose();
  if (_plek >= 0) { ipm_dns_cancel(_plek); _plek = -1; }
  if (_idx == 0) {
    IPAddress lit;
    if (lit.fromString(_srv)) { sendUdp((uint32_t)lit); return; }      // een IP-adres hoeft niet door DNS
    _plek = ipm_dns_start(_srv);
    if (_plek < 0) { serverFailed(NF_DNS); return; }
    _deadline = millis() + NTP_DNS_TIMEOUT;
    _ph = NP_DNS;
    return;
  }
  if (_idx == 1 && _cfg.gw) {
    uint32_t gw = (uint32_t)WiFi.gatewayIP();
    if (gw == 0) { serverFailed(NF_GEENGW); return; }
    sendUdp(gw);
    return;
  }
  finishFail();                              // alle servers gehad
}

static void startPoging() {
  _idx = 0; _why = NF_NONE; _parse_why = SNTP_OK;
  tryServer();
}

static void pollDns() {
  uint32_t ip = 0;
  int r = ipm_dns_poll(_plek, &ip);
  if (r == 0) {
    if (passed(_deadline)) { ipm_dns_cancel(_plek); _plek = -1; serverFailed(NF_DNS); }
    return;
  }
  _plek = -1;
  if (r < 0 || ip == 0) { serverFailed(NF_DNS); return; }
  sendUdp(ip);
}

static void pollUdp() {
  for (int ronde = 0; ronde < 4; ronde++) {
    uint8_t rb[96];
    struct sockaddr_in van;
    socklen_t vl = sizeof(van);
    int n = recvfrom(_sock, rb, sizeof(rb), 0, (struct sockaddr*)&van, &vl);
    if (n < 0) break;                                                  // niets te halen
    uint32_t unix_t = 0;
    SntpRes r = sntpParse(rb, (size_t)n, van.sin_addr.s_addr, _ip, _oh, _ol, &unix_t);
    if (r == SNTP_OK) { finishOk(unix_t); return; }
    /* Ruis die niet voor ons bedoeld is -- een andere afzender, een afgekapt
     * pakket, een antwoord dat onze vraag niet herhaalt -- negeren we en we blijven
     * wachten op het echte antwoord. Een serverantwoord dat er WEL op lijkt maar
     * niet deugt (kiss-of-death, onsynchroon, verkeerde modus) is een afwijzing
     * van deze server. */
    if (r == SNTP_BRON || r == SNTP_KORT || r == SNTP_ORIGIN) continue;
    _parse_why = r;
    serverFailed(NF_AFGEWEZEN);
    return;
  }
  if (passed(_deadline)) serverFailed(NF_TIMEOUT);
}

// -------------------------------------------------------------------- publiek

void ntp_set_apply(NtpApplyFn fn) { _apply = fn; }

void ntp_begin(fs::FS& fs, bool armed) {
  _fs = &fs;
  _armed = armed;
  ntpSchedReset(&_sch);
  ntpLoad();
  _begonnen = true;
  Serial.printf("NtpClient: %s, server %s, elke %u u%s\n", _cfg.on ? "aan" : "uit", _srv,
                (unsigned)_cfg.iv_h, armed ? "" : " (veilige modus: niet actief)");
}

void ntp_loop(const NtpHostObs& h) {
  if (!_begonnen) return;
  unsigned long now = millis();
  if (_dirty && passed(_save_due)) {
    if (brn_allow_write("ntp")) { ntpSave(); _dirty = false; }
    else _save_due = now + NTP_SAVE_RETRY_MS;
  }
  _wifi_up = h.wifi_up;
  NtpAct a = ntpSchedStep(_cfg, _sch, (uint32_t)now, h.wifi_up, h.inert || !_armed);
  if (a == NTP_ABORT) { afbreken(); return; }          // wifi weg of uit gezet: GEEN mislukking
  if (a == NTP_START) startPoging();
  if (_ph == NP_DNS) pollDns();
  else if (_ph == NP_WACHT) pollUdp();
}

long ntp_last_ok_ago_s() { return _ok_at == 0 ? -1L : (long)((millis() - _ok_at) / 1000UL); }

// ---------------------------------------------------------------------- tekst

static const char* resText(int res) {
  switch (res) {
    case CLK_GEZET_KOUD: return "klok stond niet, nu gezet";
    case CLK_BIJGEZET:   return "klok bijgezet";
    case CLK_GELIJK:     return "stond al gelijk";
    case CLK_VOOR:       return "onze klok loopt voor; niet teruggezet";
    case CLK_BUITEN:     return "tijd buiten het toegestane venster";
    default:             return "geen klok om te zetten";
  }
}

static const char* sntpWhy(SntpRes r) {
  switch (r) {
    case SNTP_MODE: return "geen serverantwoord";
    case SNTP_VERSIE: return "verkeerde versie";
    case SNTP_LI: return "server niet gesynchroniseerd";
    case SNTP_KOD: return "kiss-of-death";
    case SNTP_STRATUM: return "server onsynchroon (stratum)";
    case SNTP_NUL: return "geen tijd in antwoord";
    default: return "antwoord afgewezen";
  }
}

static void failText(char* b, size_t m) {
  switch (_why) {
    case NF_DNS: snprintf(b, m, "naam niet op te lossen"); break;
    case NF_TIMEOUT: snprintf(b, m, "geen antwoord (time-out)"); break;
    case NF_AFGEWEZEN: snprintf(b, m, "%s", sntpWhy(_parse_why)); break;
    case NF_SOCKET: snprintf(b, m, "geen socket"); break;
    case NF_GEENGW: snprintf(b, m, "geen gateway bekend"); break;
    default: snprintf(b, m, "mislukt"); break;
  }
}

static long nextInS() {
  if (!_cfg.on) return -1;
  if (_sch.busy) return 0;
  uint32_t now = (uint32_t)millis();
  if (_sch.has_retry) { int32_t d = (int32_t)(_sch.retry_at - now); return d > 0 ? d / 1000 : 0; }
  if (_sch.need_connect) return 0;
  if (_cfg.iv_h > 0 && _sch.has_next) { int32_t d = (int32_t)(_sch.next_periodic - now); return d > 0 ? d / 1000 : 0; }
  return -1;
}

static void statusText(char* b, size_t m) {
  char last[80], next[28];
  if (_last_kind == 0) snprintf(last, sizeof(last), "nog geen poging");
  else if (_last_kind == 1) snprintf(last, sizeof(last), "%lu min geleden: %s (%+lds)",
                                     (unsigned long)((millis() - _last_at) / 60000UL), resText(_last_res), _last_delta);
  else {
    char w[40];
    failText(w, sizeof(w));
    snprintf(last, sizeof(last), "%lu min geleden: %s", (unsigned long)((millis() - _last_at) / 60000UL), w);
  }
  long n = nextInS();
  if (!_cfg.on) snprintf(next, sizeof(next), "uit");
  else if (!_wifi_up) snprintf(next, sizeof(next), "wacht op wifi");
  else if (n < 0) snprintf(next, sizeof(next), "bij verbinden");
  else if (n < 120) snprintf(next, sizeof(next), "over %lds", n);
  else if (n < 7200) snprintf(next, sizeof(next), "over %ld min", n / 60);
  else snprintf(next, sizeof(next), "over %ld u", n / 3600);
  snprintf(b, m, "ntp %s %s/%uu%s | %s | gezet %lu gelijk %lu voor %lu buiten %lu fout %lu | volgende %s",
           _cfg.on ? "aan" : "UIT", _srv, (unsigned)_cfg.iv_h, _cfg.gw ? "+gw" : "", last,
           (unsigned long)_n_set, (unsigned long)_n_eq, (unsigned long)_n_ahead, (unsigned long)_n_bad,
           (unsigned long)_n_fail, next);
}

// ---------------------------------------------------------------------- CLI

static char* nextWord(char** cur) {
  char* p = *cur;
  while (*p == ' ') p++;
  if (*p == 0) { *cur = p; return nullptr; }
  char* w = p;
  while (*p && *p != ' ') p++;
  if (*p) *p++ = 0;
  *cur = p;
  return w;
}

bool ntp_command(const char* rest, char* reply, size_t max) {
  if (reply == nullptr || max < 8) return false;
  char buf[96];
  if (rest == nullptr) rest = "";
  if (strlen(rest) >= sizeof(buf)) { snprintf(reply, max, "Err - ntp: opdracht te lang"); return true; }
  strcpy(buf, rest);
  char* cur = buf;
  char* w = nextWord(&cur);
  if (w == nullptr || strcmp(w, "status") == 0) { statusText(reply, max); return true; }
  for (char* p = w; *p; p++) *p = (char)tolower((unsigned char)*p);

  if (strcmp(w, "nu") == 0 || strcmp(w, "now") == 0) {
    if (!_cfg.on) { snprintf(reply, max, "Err - ntp staat uit ('ntp aan')"); return true; }
    if (!_wifi_up) { snprintf(reply, max, "Err - wifi is niet verbonden; ntp draait alleen met wifi aan"); return true; }
    _sch.manual = true;
    snprintf(reply, max, "OK - poging staat klaar; de uitslag staat zo in 'ntp'");
    return true;
  }
  if (strcmp(w, "aan") == 0 || strcmp(w, "on") == 0) { _cfg.on = true; markDirty(); snprintf(reply, max, "OK - ntp aan: %s, elke %u u", _srv, (unsigned)_cfg.iv_h); return true; }
  if (strcmp(w, "uit") == 0 || strcmp(w, "off") == 0) { _cfg.on = false; markDirty(); snprintf(reply, max, "OK - ntp uit; de klok blijft zoals hij is"); return true; }
  if (strcmp(w, "server") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "server: %s%s", _srv, _cfg.gw ? " (terugval: gateway)" : ""); return true; }
    if (nextWord(&cur) != nullptr) { snprintf(reply, max, "Err - server: een naam of IP-adres, zonder spaties"); return true; }
    if (strcmp(a, "standaard") == 0 || strcmp(a, "default") == 0) a = (char*)NTP_SRV_DEFAULT;
    if (!srvOk(a)) { snprintf(reply, max, "Err - server: IP of hostnaam, alleen letters, cijfers, . en -, max %d tekens", NTP_SRV_MAX - 1); return true; }
    strcpy(_srv, a);
    markDirty();
    _sch.need_connect = _wifi_up;                   // direct opnieuw proberen met de nieuwe server
    _sch.has_retry = false; _sch.fails = 0;
    snprintf(reply, max, "OK - server %s", _srv);
    return true;
  }
  if (strcmp(w, "interval") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "interval: %u u (0 = alleen na het verbinden)", (unsigned)_cfg.iv_h); return true; }
    if (nextWord(&cur) != nullptr) { snprintf(reply, max, "Err - interval: een getal"); return true; }
    char* e = nullptr; long v = strtol(a, &e, 10);
    if (e == a || *e != 0 || v < 0 || v > NTP_IV_MAX_H) { snprintf(reply, max, "Err - interval 0..%d uur (0 = alleen na het verbinden)", NTP_IV_MAX_H); return true; }
    _cfg.iv_h = (uint16_t)v;
    if (v > 0 && _sch.has_next) _sch.next_periodic = (uint32_t)millis() + (uint32_t)v * 3600000UL;
    if (v == 0) _sch.has_next = false;
    markDirty();
    snprintf(reply, max, "OK - elke %ld u", v);
    return true;
  }
  if (strcmp(w, "gateway") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "gateway als tweede server: %s", _cfg.gw ? "aan" : "uit"); return true; }
    if (strcmp(a, "aan") == 0 || strcmp(a, "on") == 0) _cfg.gw = true;
    else if (strcmp(a, "uit") == 0 || strcmp(a, "off") == 0) _cfg.gw = false;
    else { snprintf(reply, max, "Err - 'ntp gateway aan|uit'"); return true; }
    markDirty();
    snprintf(reply, max, "OK - gateway als tweede server: %s", _cfg.gw ? "aan" : "uit");
    return true;
  }
  snprintf(reply, max, "Err - ntp [status|nu|server <naam|ip|standaard>|interval <uren>|gateway aan|uit|aan|uit]");
  return true;
}

// ----------------------------------------------------------------------- JSON

size_t ntp_json(char* out, size_t max, NtpEscFn esc, bool clock_ok, uint32_t clock_now) {
  if (out == nullptr || esc == nullptr || max < 400) return 0;
  char es[NTP_SRV_MAX * 2 + 4], er[100], ew[60];
  esc(es, sizeof(es), _srv);
  if (_last_kind == 1) snprintf(er, sizeof(er), "%s", resText(_last_res));
  else if (_last_kind == 2) failText(er, sizeof(er));
  else er[0] = 0;
  esc(ew, sizeof(ew), er);
  long ago = _last_kind ? (long)((millis() - _last_at) / 1000UL) : -1L;
  int st = !_cfg.on ? 0 : (!_wifi_up ? 1 : (_sch.busy ? 2 : 3));
  int n = snprintf(out, max,
    "{\"on\":%u,\"srv\":\"%s\",\"iv\":%u,\"gw\":%u,\"st\":%d,\"fails\":%u,\"next\":%ld,"
    "\"clk\":{\"ok\":%u,\"now\":%lu},"
    "\"last\":{\"kind\":%d,\"ago\":%ld,\"code\":%d,\"res\":\"%s\",\"delta\":%ld,\"okago\":%ld},"
    "\"n\":{\"set\":%lu,\"eq\":%lu,\"ahead\":%lu,\"bad\":%lu,\"fail\":%lu}}",
    _cfg.on ? 1u : 0u, es, (unsigned)_cfg.iv_h, _cfg.gw ? 1u : 0u, st, (unsigned)_sch.fails, nextInS(),
    clock_ok ? 1u : 0u, (unsigned long)(clock_ok ? clock_now : 0),
    (int)_last_kind, ago, _last_kind == 1 ? _last_res : (_last_kind == 2 ? 100 + (int)_why : -1), ew, _last_delta,
    ntp_last_ok_ago_s(),
    (unsigned long)_n_set, (unsigned long)_n_eq, (unsigned long)_n_ahead, (unsigned long)_n_bad, (unsigned long)_n_fail);
  if (n < 0 || (size_t)n >= max) return 0;
  return (size_t)n;
}
