#include "WifiAuto.h"
#include "IpMonitor.h"
#include "PowerWatch.h"
#include "BrownOut.h"
#include "AlertLog.h"

#include <WiFi.h>

/* De gateway-ping met de hand, en niet via esp_ping(): dezelfde reden als in
 * IpMonitor.h. Alles gebeurt in onze lus en keert meteen terug; er loopt nooit
 * meer dan een ping tegelijk, en alleen terwijl de ingang 'gateway' gekozen is
 * en er verbinding is. */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <lwip/inet_chksum.h>
#include <lwip/prot/ip.h>
#include <lwip/prot/ip4.h>
#include <lwip/prot/icmp.h>

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define WA_FILE            "/wifiauto.json"
#define WA_TICK_MS         500UL
#define WA_SAVE_DELAY_MS   1500UL
#define WA_SAVE_RETRY_MS   60000UL    // geweigerd door de brownout-poort: pas over een minuut weer proberen
#define WA_CMD_MAX         480
#define WA_GW_ID           0x5741
#define WA_GW_DATA         32
#define WA_GW_TIMEOUT_MS   1500UL
#define WA_GW_GAP_WINDOW   1500UL     // tussen twee pings in een venster
#define WA_GW_GAP_WATCH    30000UL    // tussen twee pings als wifi gewoon aan staat
#define WA_GW_SETTLE_MS    2000UL     // na het verbinden eerst even tot rust komen

// -------------------------------------------------------------- toestand

static fs::FS*  _fs = nullptr;
static WaCfg    _cfg;
static char     _names[WA_NMON][IPM_NAME_MAX];   // gekozen IpMonitor-monitors
static WaState  _st;
static WaHostObs _host;
static WaTri    _last_in[WA_NIN];                // laatste meting, voor de site
static bool     _last_alert = false;
static bool     _begonnen = false;

static bool          _dirty = false;
static unsigned long _save_due = 0;
static unsigned long _last_tick = 0;
static bool          _tick_valid = false;
static bool          _req_window = false;

static WaTri         _batt_prev = WA_U;
static bool          _sta_prev = false;
static unsigned long _sta_since = 0;

static uint32_t      _mon_base[WA_NMON];
static bool          _mon_have[WA_NMON];
static unsigned long _mon_req[WA_NMON];

static bool passed(unsigned long t) { return (long)(millis() - t) >= 0; }

static uint32_t secsUntil(uint32_t deadline) {
  int32_t d = (int32_t)(deadline - (uint32_t)millis());
  return d > 0 ? (uint32_t)(d / 1000) : 0;
}

static uint32_t secsSince(uint32_t t) { return (uint32_t)((uint32_t)millis() - t) / 1000UL; }

static void markDirty() {
  _dirty = true;
  _save_due = millis() + WA_SAVE_DELAY_MS;
  if (_save_due == 0) _save_due = 1;
}

/* Een tekst veilig als monitornaam? Zelfde tekenverzameling als IpMonitor
 * (letters, cijfers en - _ . :), want de naam komt in het bestand, in de JSON
 * en in een commando, en daar mag niets in dat daar iets anders betekent. */
static bool naamOk(const char* s) {
  if (s == nullptr || *s == 0 || strlen(s) >= IPM_NAME_MAX) return false;
  for (const char* p = s; *p; p++) {
    char c = *p;
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_' || c == '.' || c == ':';
    if (!ok) return false;
  }
  return true;
}

static void defaults() {
  waCfgDefaults(&_cfg);
  memset(_names, 0, sizeof(_names));
}

// --------------------------------------------------------------- opslag

static void waSave() {
  if (_fs == nullptr) return;
  fs::File f = _fs->open(WA_FILE, "w");
  if (!f) return;
  f.printf("{\"v\":1,\"in\":%u,\"or\":%u,\"wt\":%u,\"iv\":%u,\"wd\":%u,\"gr\":%u,\"bp\":%u,\"mons\":[",
           (unsigned)_cfg.fixed, _cfg.or_logic ? 1u : 0u, (unsigned)_cfg.wait_min,
           (unsigned)_cfg.every_min, (unsigned)_cfg.win_s, (unsigned)_cfg.grace_min,
           (unsigned)_cfg.batt_pct);
  for (int i = 0; i < _cfg.nmon; i++) f.printf("%s\"%s\"", i ? "," : "", _names[i]);
  f.print(']');
  /* "on" als LAATSTE veld, precies zoals pfSave() en ipmSave() het doen: alles
   * hierboven is inert zolang de modus uitstaat. Een bestand dat halverwege
   * afbreekt (een brownout tijdens de schrijfactie) levert dan een UIT-modus
   * op, en niet een modus die half geconfigureerd wifi gaat uitzetten. */
  if (_cfg.on) f.print(",\"on\":1");
  f.print("}\n");
  f.close();
}

// Kleine JSON-lezer; zelfde aanpak als in IpMonitor.cpp, met opzet strenger.
static const char* jveld(const char* p, const char* eind, const char* sleutel) {
  size_t n = strlen(sleutel);
  for (const char* q = p; q + n + 3 <= eind; q++) {
    if (*q != '"') continue;
    if (memcmp(q + 1, sleutel, n) != 0) continue;
    if (q[1 + n] != '"') continue;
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

/* Ontbreekt het bestand: standaard, UIT. Is het er maar niet in orde -- een veld
 * mist, valt buiten zijn grenzen, de namenlijst is stuk -- dan geldt het
 * geheel niet: ook standaard en UIT. Een half gelezen configuratie die wifi
 * uitzet is erger dan een modus die niet aanstaat. */
static void waLoad() {
  defaults();
  if (_fs == nullptr || !_fs->exists(WA_FILE)) return;
  fs::File f = _fs->open(WA_FILE, "r");
  if (!f) return;
  size_t n = f.size();
  if (n == 0 || n > 2048) { f.close(); return; }
  char* buf = (char*)malloc(n + 1);
  if (buf == nullptr) { f.close(); return; }
  size_t gelezen = f.read((uint8_t*)buf, n);
  buf[gelezen] = 0;
  f.close();

  const char* eind = buf + gelezen;
  /* Zoeken buiten de lijst: een monitor die iemand 'on' noemt mag de vlag niet
   * kunnen zijn. Kop = alles voor "mons", staart = alles na de sluitende haak. */
  const char* lijst = strstr(buf, "\"mons\"");
  bool ok = (lijst != nullptr);
  const char* sluit = ok ? strchr(lijst, ']') : nullptr;
  if (sluit == nullptr) ok = false;

  WaCfg c;
  waCfgDefaults(&c);
  char nm[WA_NMON][IPM_NAME_MAX];
  memset(nm, 0, sizeof(nm));
  long v = 0;

  if (ok) {
    const char* kop = lijst;
    const char* staart = sluit + 1;
    if (!(jnum(buf, kop, "v", &v) && v == 1)) ok = false;
    if (ok && jnum(buf, kop, "in", &v) && v >= 0 && v <= 255) c.fixed = (uint8_t)v; else ok = false;
    if (ok && jnum(buf, kop, "or", &v) && (v == 0 || v == 1)) c.or_logic = (v == 1); else ok = false;
    if (ok && jnum(buf, kop, "wt", &v) && v >= 0 && v <= 65535) c.wait_min = (uint16_t)v; else ok = false;
    if (ok && jnum(buf, kop, "iv", &v) && v >= 0 && v <= 65535) c.every_min = (uint16_t)v; else ok = false;
    if (ok && jnum(buf, kop, "wd", &v) && v >= 0 && v <= 65535) c.win_s = (uint16_t)v; else ok = false;
    if (ok && jnum(buf, kop, "gr", &v) && v >= 0 && v <= 65535) c.grace_min = (uint16_t)v; else ok = false;
    if (ok && jnum(buf, kop, "bp", &v) && v >= 0 && v <= 255) c.batt_pct = (uint8_t)v; else ok = false;

    if (ok) {
      const char* p = strchr(lijst, '[');
      int k = 0;
      while (ok && p != nullptr && p < sluit) {
        const char* a = (const char*)memchr(p, '"', (size_t)(sluit - p));
        if (a == nullptr) break;
        const char* b = (const char*)memchr(a + 1, '"', (size_t)(sluit - a - 1));
        if (b == nullptr) { ok = false; break; }
        size_t len = (size_t)(b - a - 1);
        if (k >= WA_NMON || len == 0 || len >= IPM_NAME_MAX) { ok = false; break; }
        memcpy(nm[k], a + 1, len);
        nm[k][len] = 0;
        if (!naamOk(nm[k])) { ok = false; break; }
        k++;
        p = b + 1;
      }
      c.nmon = (uint8_t)k;
    }
    if (ok && !waCfgValid(c)) ok = false;
    if (ok && jnum(staart, eind, "on", &v) && v != 0) c.on = true;   // ontbreekt = uit
  }

  free(buf);
  if (!ok) {
    Serial.println("WifiAuto: bestand ongeldig, standaardwaarden en modus UIT");
    return;
  }
  _cfg = c;
  memcpy(_names, nm, sizeof(_names));
}

// ------------------------------------------------------- gateway-ping

struct Gw {
  int      sock;
  uint32_t ip;
  uint16_t seq;
  bool     waiting;
  unsigned long sent, next;
  uint32_t probes, fails;
  bool     last_ok;
};
static Gw _gw = { -1, 0, 0, false, 0, 0, 0, 0, false };

static void gwClose() {
  if (_gw.sock >= 0) { close(_gw.sock); _gw.sock = -1; }
  _gw.waiting = false;
}

static void gwReset() {
  gwClose();
  _gw.ip = 0;
  _gw.probes = 0; _gw.fails = 0; _gw.last_ok = false; _gw.next = 0;
}

static bool gwSend(uint32_t ip) {
  _gw.sock = socket(AF_INET, SOCK_RAW, IP_PROTO_ICMP);
  if (_gw.sock < 0) return false;
  int fl = fcntl(_gw.sock, F_GETFL, 0);
  if (fl < 0 || fcntl(_gw.sock, F_SETFL, fl | O_NONBLOCK) != 0) { gwClose(); return false; }

  uint8_t pak[sizeof(struct icmp_echo_hdr) + WA_GW_DATA];
  struct icmp_echo_hdr* h = (struct icmp_echo_hdr*)pak;
  ICMPH_TYPE_SET(h, ICMP_ECHO);
  ICMPH_CODE_SET(h, 0);
  h->chksum = 0;
  h->id = htons(WA_GW_ID);
  h->seqno = htons(++_gw.seq);
  for (int i = 0; i < WA_GW_DATA; i++) pak[sizeof(struct icmp_echo_hdr) + i] = (uint8_t)('a' + (i % 26));
  h->chksum = inet_chksum(pak, sizeof(pak));

  struct sockaddr_in naar;
  memset(&naar, 0, sizeof(naar));
  naar.sin_family = AF_INET;
  naar.sin_addr.s_addr = ip;
  int n = sendto(_gw.sock, pak, sizeof(pak), 0, (struct sockaddr*)&naar, sizeof(naar));
  if (n != (int)sizeof(pak)) { gwClose(); return false; }
  return true;
}

/* Een raw ICMP-socket krijgt AL het ICMP van de node te zien, ook de antwoorden
 * op de pings van IpMonitor; filteren op afzender, id en volgnummer is dus
 * nodig. Ons id verschilt van dat van IpMonitor (die kiest een willekeurig). */
static bool gwPoll(uint32_t ip) {
  for (int ronde = 0; ronde < 4; ronde++) {
    uint8_t rb[128];
    struct sockaddr_in van;
    socklen_t vl = sizeof(van);
    int n = recvfrom(_gw.sock, rb, sizeof(rb), 0, (struct sockaddr*)&van, &vl);
    if (n < 0) return false;
    if (n < (int)sizeof(struct ip_hdr)) continue;
    struct ip_hdr* iph = (struct ip_hdr*)rb;
    int hlen = IPH_HL(iph) * 4;
    if (hlen < 20 || n < hlen + (int)sizeof(struct icmp_echo_hdr)) continue;
    struct icmp_echo_hdr* h = (struct icmp_echo_hdr*)(rb + hlen);
    if (ICMPH_TYPE(h) != ICMP_ER) continue;
    if (ntohs(h->id) != WA_GW_ID || ntohs(h->seqno) != _gw.seq) continue;
    if (van.sin_addr.s_addr != ip) continue;
    return true;
  }
  return false;
}

static void gwRun(bool want, bool up, bool in_window, unsigned long now) {
  if (!want || !up) { gwReset(); return; }
  uint32_t gip = (uint32_t)WiFi.gatewayIP();
  if (gip == 0) { gwClose(); _gw.ip = 0; return; }
  if (gip != _gw.ip) {                       // ander adres (DHCP): opnieuw beginnen
    gwClose();
    _gw.ip = gip; _gw.probes = 0; _gw.fails = 0; _gw.last_ok = false; _gw.next = 0;
  }
  if (!_gw.waiting) {
    if (now - _sta_since < WA_GW_SETTLE_MS) return;
    if (_gw.next != 0 && (long)(now - _gw.next) < 0) return;
    if (!gwSend(gip)) {                      // geen socket: geen oordeel, over een poos weer
      _gw.next = now + 5000UL;
      return;
    }
    _gw.waiting = true;
    _gw.sent = now;
    return;
  }
  bool ok = gwPoll(gip);
  if (!ok && (now - _gw.sent) < WA_GW_TIMEOUT_MS) return;
  gwClose();
  _gw.probes++;
  if (ok) { _gw.last_ok = true; _gw.fails = 0; }
  else    { _gw.last_ok = false; if (_gw.fails < 0xFFFF) _gw.fails++; }
  _gw.next = now + (in_window ? WA_GW_GAP_WINDOW : WA_GW_GAP_WATCH);
  if (_gw.next == 0) _gw.next = 1;
}

// ------------------------------------------------------------ ingangen

static bool isActive(const WaHostObs& h) {
  return _cfg.on && !h.inert && waSelMask(_cfg) != 0;
}

static void sample(WaObs& o, const WaHostObs& h, unsigned long now) {
  for (int i = 0; i < WA_NIN; i++) o.in[i] = WA_U;
  o.alert_pending = false;

  bool up = h.wifi_on && h.sta_up;
  if (up && !_sta_prev) {                    // de verbinding is er (weer): alles opnieuw beoordelen
    _sta_since = now;
    gwReset();
    memset(_mon_have, 0, sizeof(_mon_have));
  } else if (!up && _sta_prev) {
    gwReset();
    memset(_mon_have, 0, sizeof(_mon_have));
  }
  _sta_prev = up;

  if (!isActive(h)) {
    gwClose();
    for (int i = 0; i < WA_NIN; i++) _last_in[i] = WA_U;
    return;
  }

  const uint32_t sel = waSelMask(_cfg);
  const bool in_window = (_st.phase == WA_PH_WINDOW);

  if ((sel >> WA_IN_WIFI) & 1u) {
    o.in[WA_IN_WIFI] = waWifiInput(h.sta_configured, up, in_window, (uint32_t)((uint32_t)now - _st.win_start));
  }
  gwRun(((sel >> WA_IN_GW) & 1u) != 0, up, in_window, now);
  if ((sel >> WA_IN_GW) & 1u) {
    o.in[WA_IN_GW] = waGwInput(up, _gw.ip != 0, _gw.probes, _gw.last_ok, _gw.fails);
  }
  if ((sel >> WA_IN_PW) & 1u) {
    o.in[WA_IN_PW] = waPwInput(pw_enabled(), (int)pw_state());
  }
  if ((sel >> WA_IN_BATT) & 1u) {
    _batt_prev = waBattInput(brn_known(), brn_pct(), _cfg.batt_pct, _batt_prev);
    o.in[WA_IN_BATT] = _batt_prev;
  }

  for (int k = 0; k < _cfg.nmon && k < WA_NMON; k++) {
    int idx = ipm_find_name(_names[k]);
    IpmInfo inf;
    bool ex = (idx >= 0) && ipm_info(idx, &inf);
    uint32_t fresh = 0, fouten = 0;
    bool mon_on = false;
    if (ex && up) {
      if (!_mon_have[k] || inf.metingen < _mon_base[k]) { _mon_base[k] = inf.metingen; _mon_have[k] = true; }
      fresh = inf.metingen - _mon_base[k];
      fouten = inf.fouten;
      mon_on = inf.aan;
      /* Direct laten meten: een uitslag van voor de uitval telt niet, en een
       * monitor met een interval van uren komt anders in dit venster nooit aan
       * de beurt. Een eerste mislukking is geen oordeel: dan een tweede meting
       * ('ipmon test'-mechanisme, ipm_measure_now()). */
      bool need = (fresh == 0) || (fresh == 1 && fouten >= 1);
      if (need && mon_on && !inf.bezig && (uint32_t)(now - _mon_req[k]) >= 3000UL) {
        ipm_measure_now(idx);
        _mon_req[k] = now;
      }
    }
    o.in[WA_IN_MON0 + k] = waMonInput(ipm_enabled(), ex, mon_on, up, fresh, fouten);
  }

  o.alert_pending = ipm_alert_pending();
  for (int i = 0; i < WA_NIN; i++) _last_in[i] = o.in[i];
}

// ------------------------------------------------------------- publiek

static const char* phaseName(uint8_t p) {
  switch (p) {
    case WA_PH_WATCH:  return "wacht";
    case WA_PH_SLEEP:  return "uit";
    case WA_PH_WINDOW: return "venster";
    default:           return "niet actief";
  }
}

void wa_begin(fs::FS& fs) {
  _fs = &fs;
  waStateReset(&_st);
  memset(&_host, 0, sizeof(_host));
  for (int i = 0; i < WA_NIN; i++) _last_in[i] = WA_U;
  memset(_mon_have, 0, sizeof(_mon_have));
  memset(_mon_req, 0, sizeof(_mon_req));
  waLoad();
  _begonnen = true;
  Serial.printf("WifiAuto: netuitval-modus %s, %u ingang(en)\n", _cfg.on ? "AAN" : "uit",
                (unsigned)(__builtin_popcount(waSelMask(_cfg))));
}

WaAct wa_tick(const WaHostObs& h) {
  if (!_begonnen) return WA_ACT_NONE;
  unsigned long now = millis();
  _host = h;

  if (_dirty && passed(_save_due)) {
    if (brn_allow_write("netuitval")) { waSave(); _dirty = false; }
    else _save_due = now + WA_SAVE_RETRY_MS;
  }

  if (_tick_valid && (now - _last_tick) < WA_TICK_MS) return WA_ACT_NONE;
  _last_tick = now;
  _tick_valid = true;

  WaObs o;
  o.now = (uint32_t)now;
  o.uptime_ms = (uint32_t)now;
  o.inert = h.inert;
  o.blocked = h.blocked;
  o.wifi_on = h.wifi_on;
  o.window_now = _req_window;
  sample(o, h, now);
  _last_alert = o.alert_pending;

  uint8_t before = _st.phase;
  WaAct a = waStep(_cfg, _st, o);
  _req_window = false;

  /* De meldingenlijst (AlertLog, alleen RAM): alleen de overgangen die iets
   * zeggen -- wifi uit, en wifi weer aan -- en niet elk luistervenster, dat
   * zou de ring van twintig in een dag vol zetten. */
  if (a == WA_ACT_SLEEP && before == WA_PH_WATCH) {
    char t[ALOG_TEXT_MAX];
    snprintf(t, sizeof(t), "WiFi uit (netuitval): de regel was %u min waar", (unsigned)_cfg.wait_min);
    alog_add(ALOG_NETUITVAL, "netuitval", t, false, ALOG_VIA_GEEN, (uint32_t)now);
  } else if ((before == WA_PH_SLEEP || before == WA_PH_WINDOW) && _st.phase == WA_PH_WATCH) {
    const char* t = _st.why == WA_WHY_FALSE   ? "WiFi blijft aan: het netwerk is terug"
                  : _st.why == WA_WHY_TIMEOUT ? "WiFi weer aan: de regel bleef onbekend"
                  : _st.why == WA_WHY_MANUAL  ? "WiFi weer aan: handmatig aangezet"
                  :                             "WiFi weer aan: iemand is bezig";
    alog_add(ALOG_NETUITVAL, "netuitval", t, true, ALOG_VIA_GEEN, (uint32_t)now);
  } else if ((before == WA_PH_SLEEP || before == WA_PH_WINDOW) && _st.phase == WA_PH_IDLE) {
    alog_add(ALOG_NETUITVAL, "netuitval", "WiFi weer aan: netuitval uitgezet", true, ALOG_VIA_GEEN, (uint32_t)now);
  }

  if (_st.phase != before) {
    Serial.printf("WifiAuto: %s -> %s (reden %u, regel %u)\n", phaseName(before),
                  phaseName(_st.phase), (unsigned)_st.why, (unsigned)_st.last_res);
  }
  return a;
}

bool wa_holds_off()  { return _st.phase == WA_PH_SLEEP; }
bool wa_in_window()  { return _st.phase == WA_PH_WINDOW; }
bool wa_enabled()    { return _cfg.on; }
uint8_t wa_phase()  { return _st.phase; }
uint8_t wa_inert()  { return _host.inert ? (_host.inert_why == 2 ? 2 : 1) : 0; }
bool wa_can_enable() { return waSelMask(_cfg) != 0; }

bool wa_set_on(bool on) {
  if (on && !wa_can_enable()) return false;
  if (_cfg.on != on) {
    _cfg.on = on;
    markDirty();
  }
  return true;
}

// ----------------------------------------------------------------- tekst

static int ap(char* b, size_t m, int p, const char* fmt, ...) {
  if (p < 0 || (size_t)p >= m) return p;
  va_list va;
  va_start(va, fmt);
  int n = vsnprintf(b + p, m - p, fmt, va);
  va_end(va);
  if (n < 0) return p;
  return p + n;
}

static void inputsText(char* b, size_t m) {
  int p = 0;
  b[0] = 0;
  if (_cfg.fixed & 1) p = ap(b, m, p, "%swifi", p ? "," : "");
  if (_cfg.fixed & 2) p = ap(b, m, p, "%sgateway", p ? "," : "");
  if (_cfg.fixed & 4) p = ap(b, m, p, "%slading", p ? "," : "");
  if (_cfg.fixed & 8) p = ap(b, m, p, "%saccu<%u%%", p ? "," : "", (unsigned)_cfg.batt_pct);
  for (int i = 0; i < _cfg.nmon; i++) p = ap(b, m, p, "%smon:%s", p ? "," : "", _names[i]);
  if (p == 0) snprintf(b, m, "geen");
}

static void phaseText(char* b, size_t m) {
  uint32_t grace_left = 0;
  uint32_t grace_ms = (uint32_t)_cfg.grace_min * 60000UL;
  if ((uint32_t)millis() < grace_ms) grace_left = (grace_ms - (uint32_t)millis()) / 1000UL;

  if (!_cfg.on) { snprintf(b, m, "UIT (modus niet gekozen)"); return; }
  if (_host.inert) {
    snprintf(b, m, "niet actief: %s", _host.inert_why == 2 ? "veilige modus" : "zuinige modus staat aan");
    return;
  }
  if (waSelMask(_cfg) == 0) { snprintf(b, m, "niet actief: geen ingang gekozen"); return; }

  switch (_st.phase) {
    case WA_PH_WATCH:
      if (_host.blocked)         snprintf(b, m, "wifi blijft aan: iemand is bezig (wifi on/update)");
      else if (grace_left > 0)   snprintf(b, m, "startvenster, wifi blijft nog %u min aan", (unsigned)(grace_left / 60 + 1));
      else if (_st.hold_valid)   snprintf(b, m, "handmatig aan, regel telt over %u min", (unsigned)(secsUntil(_st.hold_until) / 60 + 1));
      else if (_st.rts_valid)    snprintf(b, m, "regel waar sinds %u min, wifi uit na %u min",
                                          (unsigned)(secsSince(_st.rts) / 60), (unsigned)_cfg.wait_min);
      else snprintf(b, m, "wacht op regel (nu %s)",
                    _st.last_res == WA_T ? "waar" : _st.last_res == WA_F ? "onwaar" : "onbekend");
      break;
    case WA_PH_SLEEP:
      snprintf(b, m, "wifi UIT sinds %u min, volgend venster over %u min",
               (unsigned)(secsSince(_st.phase_since) / 60), (unsigned)(secsUntil(_st.next_window) / 60 + 1));
      break;
    case WA_PH_WINDOW: {
      uint32_t el = secsSince(_st.win_start);
      uint32_t tot = _cfg.win_s;
      snprintf(b, m, "luistervenster, nog %u s", (unsigned)(el < tot ? tot - el : 0));
      break;
    }
    default:
      snprintf(b, m, "start");
  }
}

static void cfgText(char* b, size_t m) {
  char in[96];
  inputsText(in, sizeof(in));
  snprintf(b, m, "regel %s [%s] wacht %um, venster %us/%um, start %um",
           _cfg.or_logic ? "OF" : "EN", in, (unsigned)_cfg.wait_min, (unsigned)_cfg.win_s,
           (unsigned)_cfg.every_min, (unsigned)_cfg.grace_min);
}

void wa_status_nl(char* out, size_t max) {
  if (max == 0) return;
  char a[100], c[130];
  phaseText(a, sizeof(a));
  cfgText(c, sizeof(c));
  snprintf(out, max, "netuitval %s | %s", a, c);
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

static void lower(char* s) { for (; *s; s++) *s = (char)tolower((unsigned char)*s); }

static bool parseNum(const char* a, long lo, long hi, long* uit) {
  if (a == nullptr || *a == 0) return false;
  char* e = nullptr;
  long v = strtol(a, &e, 10);
  if (e == a || *e != 0 || v < lo || v > hi) return false;
  *uit = v;
  return true;
}

/* 'ingang <lijst>'. Zonder voorvoegsel vervangt de lijst alles; met + of -
 * wordt er bijgesteld, handig over de mesh waar een lang commando airtime kost.
 * Alles of niets: een onbekende ingang laat de instelling zoals ze was. */
static bool cmdIngang(char* args, char* reply, size_t max) {
  uint8_t fixed = _cfg.fixed;
  char nn[WA_NMON][IPM_NAME_MAX];
  memcpy(nn, _names, sizeof(nn));
  int nm = _cfg.nmon;

  bool any = false, first = true;
  char* p = args;
  while (*p) {
    while (*p == ' ' || *p == ',' || *p == ';') p++;
    if (*p == 0) break;
    char* t = p;
    while (*p && *p != ' ' && *p != ',' && *p != ';') p++;
    if (*p) *p++ = 0;
    any = true;

    char sign = '+';
    if (*t == '+' || *t == '-') { sign = *t; t++; }
    else if (first) { fixed = 0; nm = 0; memset(nn, 0, sizeof(nn)); }   // zonder voorvoegsel: vervangen
    first = false;

    char key[IPM_NAME_MAX + 8];
    strncpy(key, t, sizeof(key) - 1);
    key[sizeof(key) - 1] = 0;
    lower(key);

    int bit = -1;
    if (strcmp(key, "wifi") == 0 || strcmp(key, "verbinding") == 0) bit = 0;
    else if (strcmp(key, "gateway") == 0 || strcmp(key, "gw") == 0 || strcmp(key, "ping") == 0) bit = 1;
    else if (strcmp(key, "lading") == 0 || strcmp(key, "power") == 0 || strcmp(key, "pw") == 0) bit = 2;
    else if (strcmp(key, "accu") == 0 || strcmp(key, "batt") == 0 || strcmp(key, "bat") == 0) bit = 3;
    else if (strcmp(key, "geen") == 0 || strcmp(key, "none") == 0) {
      fixed = 0; nm = 0; memset(nn, 0, sizeof(nn));
      continue;
    }

    if (bit >= 0) {
      if (sign == '+') fixed |= (uint8_t)(1u << bit); else fixed &= (uint8_t)~(1u << bit);
      continue;
    }
    if (strncmp(key, "mon:", 4) == 0 && key[4]) {
      const char* naam = t + 4;
      if (!naamOk(naam)) { snprintf(reply, max, "Err - ongeldige monitornaam '%.20s'", naam); return true; }
      if (sign == '-') {
        for (int i = 0; i < nm; i++) {
          if (strcasecmp(nn[i], naam) == 0) {
            for (int j = i; j + 1 < nm; j++) memcpy(nn[j], nn[j + 1], IPM_NAME_MAX);
            memset(nn[nm - 1], 0, IPM_NAME_MAX);
            nm--;
            break;
          }
        }
        continue;
      }
      IpmInfo inf;
      int idx = ipm_find_name(naam);
      if (idx < 0 || !ipm_info(idx, &inf)) {
        snprintf(reply, max, "Err - monitor '%.20s' bestaat niet (zie 'ipmon list')", naam);
        return true;
      }
      bool al = false;
      for (int i = 0; i < nm; i++) if (strcasecmp(nn[i], inf.naam) == 0) al = true;
      if (al) continue;
      if (nm >= WA_NMON) { snprintf(reply, max, "Err - maximaal %d monitors", WA_NMON); return true; }
      memset(nn[nm], 0, IPM_NAME_MAX);
      strncpy(nn[nm], inf.naam, IPM_NAME_MAX - 1);
      nm++;
      continue;
    }
    snprintf(reply, max, "Err - onbekende ingang '%.24s' (wifi gateway lading accu mon:<naam> geen)", t);
    return true;
  }

  if (!any) {
    char in[120];
    inputsText(in, sizeof(in));
    snprintf(reply, max, "ingangen: %s", in);
    return true;
  }

  _cfg.fixed = fixed;
  memcpy(_names, nn, sizeof(_names));
  _cfg.nmon = (uint8_t)nm;
  markDirty();
  char in[120];
  inputsText(in, sizeof(in));
  snprintf(reply, max, "OK - ingangen: %s%s", in,
           (waSelMask(_cfg) == 0 && _cfg.on) ? " (zonder ingang doet de modus niets)" : "");
  return true;
}

bool wa_command(const char* rest, char* reply, size_t max) {
  if (reply == nullptr || max < 8) return false;
  if (rest == nullptr) rest = "";
  char buf[WA_CMD_MAX];
  if (strlen(rest) >= sizeof(buf)) { snprintf(reply, max, "Err - netuitval: opdracht te lang"); return true; }
  strcpy(buf, rest);
  char* cur = buf;
  char* w = nextWord(&cur);

  if (w == nullptr) { wa_status_nl(reply, max); return true; }
  lower(w);

  if (strcmp(w, "status") == 0) { wa_status_nl(reply, max); return true; }

  if (strcmp(w, "aan") == 0 || strcmp(w, "on") == 0) {
    if (!wa_set_on(true)) { snprintf(reply, max, "Err - kies eerst minstens een ingang ('netuitval ingang wifi,...')"); return true; }
    char c[130];
    cfgText(c, sizeof(c));
    snprintf(reply, max, "OK - netuitval AAN: %s", c);
    return true;
  }
  if (strcmp(w, "uit") == 0 || strcmp(w, "off") == 0) {
    wa_set_on(false);
    snprintf(reply, max, "OK - netuitval UIT, wifi blijft/gaat weer aan");
    return true;
  }
  if (strcmp(w, "ingang") == 0 || strcmp(w, "ingangen") == 0) return cmdIngang(cur, reply, max);

  if (strcmp(w, "regel") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "regel: %s", _cfg.or_logic ? "OF (minstens een ingang)" : "EN (alle ingangen)"); return true; }
    lower(a);
    if (strcmp(a, "en") == 0 || strcmp(a, "and") == 0) _cfg.or_logic = false;
    else if (strcmp(a, "of") == 0 || strcmp(a, "or") == 0) _cfg.or_logic = true;
    else { snprintf(reply, max, "Err - 'netuitval regel en' of 'netuitval regel of'"); return true; }
    markDirty();
    snprintf(reply, max, "OK - regel %s", _cfg.or_logic ? "OF" : "EN");
    return true;
  }

  long v = 0;
  if (strcmp(w, "wacht") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "wacht: %u min", (unsigned)_cfg.wait_min); return true; }
    if (!parseNum(a, WA_WAIT_MIN, WA_WAIT_MAX, &v)) { snprintf(reply, max, "Err - wacht %d..%d minuten", WA_WAIT_MIN, WA_WAIT_MAX); return true; }
    _cfg.wait_min = (uint16_t)v; markDirty();
    snprintf(reply, max, "OK - wifi uit als de regel %u min waar is", (unsigned)v);
    return true;
  }
  if (strcmp(w, "interval") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "interval: %u min tussen vensters", (unsigned)_cfg.every_min); return true; }
    if (!parseNum(a, WA_EVERY_MIN, WA_EVERY_MAX, &v)) { snprintf(reply, max, "Err - interval %d..%d minuten", WA_EVERY_MIN, WA_EVERY_MAX); return true; }
    if ((long)_cfg.win_s + WA_MIN_ASLEEP_S > v * 60L) { snprintf(reply, max, "Err - venster van %us past niet; maak eerst 'venster' korter", (unsigned)_cfg.win_s); return true; }
    _cfg.every_min = (uint16_t)v; markDirty();
    snprintf(reply, max, "OK - elke %u min een luistervenster", (unsigned)v);
    return true;
  }
  if (strcmp(w, "venster") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "venster: %u s", (unsigned)_cfg.win_s); return true; }
    if (!parseNum(a, WA_WIN_MIN, WA_WIN_MAX, &v)) { snprintf(reply, max, "Err - venster %d..%d seconden", WA_WIN_MIN, WA_WIN_MAX); return true; }
    if (v + WA_MIN_ASLEEP_S > (long)_cfg.every_min * 60L) { snprintf(reply, max, "Err - venster moet %d s korter zijn dan het interval (%um)", WA_MIN_ASLEEP_S, (unsigned)_cfg.every_min); return true; }
    _cfg.win_s = (uint16_t)v; markDirty();
    snprintf(reply, max, "OK - luistervenster %u s", (unsigned)v);
    return true;
  }
  if (strcmp(w, "start") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "start: wifi blijft %u min na opstarten aan", (unsigned)_cfg.grace_min); return true; }
    if (!parseNum(a, WA_GRACE_MIN, WA_GRACE_MAX, &v)) { snprintf(reply, max, "Err - start %d..%d minuten", WA_GRACE_MIN, WA_GRACE_MAX); return true; }
    _cfg.grace_min = (uint16_t)v; markDirty();
    snprintf(reply, max, "OK - wifi blijft %u min na het opstarten aan", (unsigned)v);
    return true;
  }
  if (strcmp(w, "accu") == 0) {
    char* a = nextWord(&cur);
    if (a == nullptr) { snprintf(reply, max, "accu-grens: onder %u%%", (unsigned)_cfg.batt_pct); return true; }
    if (!parseNum(a, WA_BATT_LO, WA_BATT_HI, &v)) { snprintf(reply, max, "Err - accu %d..%d procent", WA_BATT_LO, WA_BATT_HI); return true; }
    _cfg.batt_pct = (uint8_t)v; markDirty();
    snprintf(reply, max, "OK - ingang accu is waar onder %u%%", (unsigned)v);
    return true;
  }
  if (strcmp(w, "nu") == 0 || strcmp(w, "now") == 0) {
    if (_st.phase != WA_PH_SLEEP) { snprintf(reply, max, "wifi staat al aan (of de modus is niet actief)"); return true; }
    _req_window = true;
    snprintf(reply, max, "OK - luistervenster volgt binnen een seconde");
    return true;
  }
  if (strcmp(w, "reset") == 0) {
    bool was = _cfg.on;
    defaults();
    markDirty();
    snprintf(reply, max, "OK - netuitval op standaard en UIT%s", was ? " (wifi gaat weer aan)" : "");
    return true;
  }
  snprintf(reply, max, "Err - netuitval [status|aan|uit|ingang|regel|wacht|interval|venster|start|accu|nu|reset]");
  return true;
}

// ------------------------------------------------------------------- JSON

struct Jb {
  char* b; size_t m; size_t p; bool ok;
};

static void jp(Jb& j, const char* fmt, ...) {
  if (!j.ok) return;
  va_list va;
  va_start(va, fmt);
  int n = vsnprintf(j.b + j.p, j.m - j.p, fmt, va);
  va_end(va);
  if (n < 0 || (size_t)n >= j.m - j.p) { j.ok = false; return; }
  j.p += (size_t)n;
}

size_t wa_json(char* out, size_t max, WaEscFn esc) {
  /* Elke tekst die hieronder de JSON in gaat, loopt door `esc` (jsonEsc() uit
   * MeshManagerNet.cpp). Daarnaast laat naamOk() alleen letters, cijfers en
   * - _ . : toe, dus er zijn twee lagen: wat niet geschermd HOEFT te worden,
   * wordt het toch. Twee keer kapotte JSON door een ongeschermd veld is genoeg
   * geweest. Zonder `esc` schrijven we niets uit. */
  if (esc == nullptr) return 0;
  char e[IPM_NAME_MAX * 2 + 4];
  Jb j = { out, max, 0, true };
  const uint32_t sel = waSelMask(_cfg);
  int inert = _host.inert ? (_host.inert_why == 2 ? 2 : 1) : 0;

  uint32_t grace_ms = (uint32_t)_cfg.grace_min * 60000UL;
  uint32_t up = (uint32_t)millis();
  uint32_t grace_left = up < grace_ms ? (grace_ms - up) / 1000UL : 0;

  uint32_t left = 0;
  if (_st.phase == WA_PH_SLEEP) left = secsUntil(_st.next_window);
  else if (_st.phase == WA_PH_WINDOW) {
    uint32_t el = secsSince(_st.win_start);
    left = el < _cfg.win_s ? _cfg.win_s - el : 0;
  }

  jp(j, "{\"on\":%u,\"inert\":%d,\"noin\":%u,\"ph\":%u,\"why\":%u,\"res\":%u,\"blk\":%u,"
        "\"or\":%u,\"sel\":%u,\"wt\":%u,\"iv\":%u,\"wd\":%u,\"gr\":%u,\"bp\":%u,"
        "\"grl\":%lu,\"hold\":%lu,\"rts\":%lu,\"left\":%lu,\"since\":%lu,\"pend\":%u,",
     _cfg.on ? 1u : 0u, inert, sel == 0 ? 1u : 0u, (unsigned)_st.phase, (unsigned)_st.why,
     (unsigned)_st.last_res, _host.blocked ? 1u : 0u,
     _cfg.or_logic ? 1u : 0u, (unsigned)_cfg.fixed, (unsigned)_cfg.wait_min, (unsigned)_cfg.every_min,
     (unsigned)_cfg.win_s, (unsigned)_cfg.grace_min, (unsigned)_cfg.batt_pct,
     (unsigned long)grace_left,
     (unsigned long)(_st.hold_valid ? secsUntil(_st.hold_until) : 0),
     (unsigned long)(_st.rts_valid ? secsSince(_st.rts) : 0),
     (unsigned long)left, (unsigned long)secsSince(_st.phase_since), _last_alert ? 1u : 0u);

  // De vier vaste ingangen: 0 onwaar, 1 waar, 2 onbekend, 3 niet gekozen.
  jp(j, "\"in\":[");
  for (int i = 0; i < 4; i++) {
    unsigned v = ((sel >> i) & 1u) ? (unsigned)_last_in[i] : 3u;
    if (_st.phase == WA_PH_SLEEP && !waMeasurableOff(i) && v != 3u) v = 2u;
    jp(j, "%s%u", i ? "," : "", v);
  }
  jp(j, "],\"mons\":[");
  for (int k = 0; k < _cfg.nmon && k < WA_NMON; k++) {
    unsigned v = (unsigned)_last_in[WA_IN_MON0 + k];
    if (_st.phase == WA_PH_SLEEP) v = 2u;
    esc(e, sizeof(e), _names[k]);
    jp(j, "%s{\"n\":\"%s\",\"v\":%u,\"ex\":%u}", k ? "," : "", e, v,
       ipm_find_name(_names[k]) >= 0 ? 1u : 0u);
  }
  jp(j, "],\"avail\":[");
  int na = ipm_count();
  for (int i = 0, w = 0; i < na; i++) {
    IpmInfo inf;
    if (!ipm_info(i, &inf)) continue;
    if (!naamOk(inf.naam)) continue;          // een naam die we niet kunnen bewaren, bieden we ook niet aan
    esc(e, sizeof(e), inf.naam);
    jp(j, "%s\"%s\"", w++ ? "," : "", e);
  }
  jp(j, "]}");
  return j.ok ? j.p : 0;
}
