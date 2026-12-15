#include "IpMonitor.h"
#include "BrownOut.h"
#include "AlertLog.h"

/* Alleen voor mesh::Utils::sha256 -- waarmee de sleutel van een
 * #hashtag-kanaal op precies dezelfde manier wordt afgeleid als elke client
 * dat doet. Zelfde include en zelfde reden als in PacketFilter.cpp. */
#include <Utils.h>

#include <WiFi.h>

/* De netwerkkant met de hand, en niet via WiFiUDP/esp_ping. De reden staat in
 * IpMonitor.h: alles hier moet in ONZE lus gebeuren en meteen terugkeren. */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <lwip/inet_chksum.h>
#include <lwip/prot/ip.h>
#include <lwip/prot/ip4.h>
#include <lwip/prot/icmp.h>
#include <lwip/dns.h>
#include <lwip/tcpip.h>
#include <esp_system.h>

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------- de grenzen

#define IPM_FILE              "/ipmon.json"
#define IPM_SAVE_DELAY_MS     5000UL   /* luie schrijfactie; SPIFFS slijt */
#define IPM_SNMP_PORT         161
#define IPM_PING_DATA         32       /* payload na de ICMP-kop */
#define IPM_PING_TIMEOUT_MS   1500UL
#define IPM_SNMP_TIMEOUT_MS   2500UL
#define IPM_DNS_TIMEOUT_MS    8000UL
#define IPM_DNS_TTL_MS        1800000UL /* een opgelost adres een half uur hergebruiken */
#define IPM_IV_MIN            10
#define IPM_IV_MAX            86400
#define IPM_IV_DEFAULT        60
#define IPM_FAILS_DEFAULT     3
#define IPM_FAILS_MAX         20

/* Na het terugkomen van wifi eerst even tot rust komen. De eerste seconden na
 * een herverbinding heeft de node nog geen route en geen DNS, en een apparaat
 * dat dan niet antwoordt is niet stuk -- wij waren weg. Zonder deze pauze
 * levert elke wifi-hik een storing per monitor op. */
#define IPM_SETTLE_MS         5000UL

/* DE REMMEN OP DE ALARMEN. Overgenomen van de mesh-monitors hierboven
 * (MON_ALERT_DEDUP_MS en vrienden in MeshManagerNet.cpp), met opzet dezelfde
 * waarden en dezelfde driedeling, want het probleem is identiek:
 *
 *   IPM_ALERT_DEDUP_MS   dezelfde monitor, kort na elkaar. Vangt het geval
 *                        waarin een apparaat op de rand van bereikbaarheid
 *                        staat en om de ronde van toestand wisselt.
 *   IPM_ALERT_REPEAT_MS  hoe vaak een monitor die WEG BLIJFT zich opnieuw
 *                        meldt. Eén melding en daarna stilte is te weinig --
 *                        dan mist wie later kijkt het hele verhaal -- en elke
 *                        ronde opnieuw is een storm.
 *   IPM_ALERT_GAP_MS     over ALLE monitors samen. De eerste rem is per
 *                        monitor en zestien stuks zouden er zestien van maken.
 *                        Deze staat om de weg naar buiten, en die is van
 *                        iedereen -- het kan een DM over LoRa zijn.
 *
 * Meldingen gaan hier niet verloren: wat niet mag vertrekken blijft als vlag
 * op de monitor staan en gaat een ronde later alsnog. De rem vertraagt, ze
 * gooit niet weg. */
#define IPM_ALERT_DEDUP_MS    60000UL
#define IPM_ALERT_REPEAT_MS   1800000UL
#define IPM_ALERT_GAP_MS      5000UL

/* De tekst van een alarm. Kort genoeg om als DM over LoRa te passen zonder dat
 * de aanroeper hem nog hoeft in te korten. */
#define IPM_ALERT_TEXT_MAX    100

// -------------------------------------------------------------- de toestand

struct IpmEntry {
  // ---- bewaard in /ipmon.json
  char     naam[IPM_NAME_MAX];
  char     host[IPM_HOST_MAX];
  char     comm[IPM_COMM_MAX];     // alleen voor SNMP
  char     oid[IPM_OID_MAX];       // alleen voor SNMP
  uint16_t interval;               // seconden
  uint8_t  soort;                  // IpmKind
  uint8_t  snmp_ver;               // 1 = v1, 2 = v2c
  uint8_t  dst;                    // IPM_DST_*, 0 = volg de globale instelling
  bool     aan;

  /* ---- alleen in RAM. Net als bij het pakketfilter staat hier met opzet
   * geen teller in het bestand: dat bestand beschrijft wat er BEWAAKT wordt,
   * en een teller die een herstart overleeft zou zeggen dat er iets gebeurd is
   * sinds een moment dat niemand kan aanwijzen. */
  uint32_t ip;                     // laatst opgeloste adres, 0 = nog niet
  unsigned long ip_ts;             // wanneer dat opgelost werd
  unsigned long volgende;          // millis van de volgende beurt
  unsigned long laatste_ok;
  unsigned long alarm_ts;          // millis van het laatste verstuurde alarm
  uint32_t n_ok;
  uint32_t n_fout;
  uint16_t fouten;                 // opeenvolgend
  uint16_t rtt;                    // ms van het laatste geslaagde antwoord
  uint8_t  uitslag;                // IpmVerdict
  bool     ooit_ok;
  bool     alarm_pending;
  bool     herstel_pending;
  char     waarde[IPM_VALUE_MAX];  // SNMP-waarde, of de reden van de storing
};

/* Eén toestandsmachine, één socket, één uitstaande vraag. Zie IpMonitor.h. */
enum IpmState { IPS_IDLE = 0, IPS_DNS, IPS_PING, IPS_SNMP };

static fs::FS*  _fs = nullptr;
static IpmEntry _mon[IPM_MAX];
static int      _count = 0;
static bool     _begonnen = false;
static bool     _enabled = false;
static bool     _disarmed = false;      // veilige modus: geladen, niet actief
static uint8_t  _drempel = IPM_FAILS_DEFAULT;
static uint32_t _alarmen = 0;
static uint32_t _niet_bezorgd = 0;      // meldingen die nergens heen konden
static IpmAlertFn _alert_cb = nullptr;
static IpmDmFn    _dm_fn = nullptr;
static IpmChanFn  _chan_fn = nullptr;

/* De bestemmingen. Globaal, met per monitor een mogelijkheid om ervan af te
 * wijken; staat die op IPM_DST_GLOBAAL (de standaard) dan geldt wat hier
 * staat. Een lege bestemming is geen fout: een node die alleen naar Serial en
 * MQTT meldt is een geldige stand. */
static uint8_t  _dst = IPM_DST_BEIDE;
static uint8_t  _dm_pfx[IPM_PFX_MAX];
static uint8_t  _dm_len = 0;            // 0 = geen contact ingesteld
static uint8_t  _ch_secret[32];
static uint8_t  _ch_len = 0;            // 0 = geen kanaal, anders 16 of 32
static char     _ch_label[IPM_CHAN_MAX] = "";

static IpmState _state = IPS_IDLE;
static int      _cur = -1;
static int      _laatste = 0;
static unsigned long _deadline = 0;
static unsigned long _probe_start = 0;
static int      _sock = -1;
static uint16_t _ident = 0;
static uint16_t _seq = 0;
static uint32_t _req_id = 0;

static bool     _net_ok = false;
static unsigned long _net_sinds = 0;
static unsigned long _laatste_alarm = 0;

static bool     _dirty = false;
static unsigned long _save_due = 0;
static bool     _loading = false;

/* DNS loopt in de tcpip-thread; deze drie zijn het enige wat er tussen de twee
 * threads gedeeld wordt, en ze worden pas gelezen als _dns_klaar staat. */
static volatile bool     _dns_klaar = false;
static volatile uint32_t _dns_ip = 0;
static char              _dns_naam[IPM_HOST_MAX];

static bool passed(unsigned long t) { return (long)(millis() - t) >= 0; }

// ----------------------------------------------------------------- opslag

static void ipmTouch() {
  if (_loading) return;
  _dirty = true;
  _save_due = millis() + IPM_SAVE_DELAY_MS;
  if (_save_due == 0) _save_due = 1;
}

/* Schrijven gaat door de brownout-poort, en dat is hier geen formaliteit: deze
 * node is zijn identiteit al eens kwijtgeraakt aan een schrijfactie tijdens
 * leeglopen. Weigert de poort, dan blijft _dirty staan en probeert ipm_loop()
 * het later gewoon opnieuw -- de instelling is dan nog in RAM. */
/* Kopieert een tekst naar een JSON-veld zonder iets dat de JSON kapot maakt.
 * Aanhalingstekens, backslashes en stuurtekens worden een underscore. Dat is
 * bewust vervangen en niet ontsnapt: de lezer hieronder zoekt tot de volgende
 * aanhalingsteken en ontsnapt niets terug, dus een \" in het bestand zou na
 * een herstart een ander woord zijn dan ervoor. De waarde van een SNMP-antwoord
 * komt van een apparaat op het netwerk en is dus geen invoer die we vertrouwen. */
static const char* ipmSchoon(char* uit, size_t max, const char* in) {
  size_t n = 0;
  for (; in && *in && n + 1 < max; in++) {
    unsigned char c = (unsigned char)*in;
    uit[n++] = (c == '"' || c == '\\' || c < 0x20) ? '_' : (char)c;
  }
  uit[n] = 0;
  return uit;
}

static void ipmSave() {
  if (_fs == nullptr) return;
  if (!brn_allow_write("ipmon")) return;

  fs::File f = _fs->open(IPM_FILE, "w");
  if (!f) return;

  f.printf("{\"v\":1,\"fails\":%u,\"dst\":%u", (unsigned)_drempel, (unsigned)_dst);
  if (_dm_len > 0) {
    f.print(",\"dm\":\"");
    for (uint8_t i = 0; i < _dm_len; i++) f.printf("%02x", _dm_pfx[i]);
    f.print('"');
  }
  if (_ch_len > 0) {
    /* De sleutel als hex en niet als base64: het is dezelfde informatie, maar
     * hex heeft geen '+', '/' of '=' en past daarmee binnen wat veiligeTekst()
     * toelaat. Eén tekenverzameling voor alles wat dit bestand in gaat. */
    f.print(",\"ch\":\"");
    for (uint8_t i = 0; i < _ch_len; i++) f.printf("%02x", _ch_secret[i]);
    char sl[IPM_CHAN_MAX];
    f.printf("\",\"chn\":\"%s\"", ipmSchoon(sl, sizeof(sl), _ch_label));
  }
  f.print(",\"mon\":[");
  for (int i = 0; i < _count; i++) {
    IpmEntry &m = _mon[i];
    char sn[IPM_NAME_MAX], sh[IPM_HOST_MAX];
    f.printf("%s{\"n\":\"%s\",\"h\":\"%s\",\"k\":%u,\"iv\":%u,\"en\":%u,\"d\":%u",
             i ? "," : "", ipmSchoon(sn, sizeof(sn), m.naam),
             ipmSchoon(sh, sizeof(sh), m.host), (unsigned)m.soort,
             (unsigned)m.interval, m.aan ? 1u : 0u, (unsigned)m.dst);
    if (m.soort == IPM_SNMP) {
      char sc[IPM_COMM_MAX], so[IPM_OID_MAX];
      f.printf(",\"c\":\"%s\",\"o\":\"%s\",\"sv\":%u",
               ipmSchoon(sc, sizeof(sc), m.comm),
               ipmSchoon(so, sizeof(so), m.oid), (unsigned)m.snmp_ver);
    }
    f.print('}');
  }
  f.print(']');
  /* "on" als LAATSTE veld, precies zoals pfSave() het doet en om dezelfde
   * reden: alles hierboven is inert zolang de bewaking uitstaat. Een bestand
   * dat halverwege afbreekt -- een brownout tijdens de schrijfactie, op een
   * zonnenode geen uitzondering -- levert dan een node op met zijn monitors
   * en de bewaking UIT, en niet een node die halve regels gaat bewaken. */
  if (_enabled) f.print(",\"on\":1");
  f.print("}\n");
  f.close();
}

// ------------------------------------------------------- JSON lezen (klein)

/* Geen ArduinoJson: die zit niet in deze build en één bestand van twee kilobyte
 * rechtvaardigt geen extra bibliotheek in een image die al tegen de
 * partitiegrens aan loopt. Deze lezer is met opzet soepel -- een veld dat hij
 * niet herkent slaat hij over, een object dat halverwege afbreekt laat de
 * eerdere monitors staan. Dat is hetzelfde uitgangspunt als bij het
 * pakketfilter: één regel geweigerd is beter dan alles geweigerd. */

static const char* jsonVeld(const char* p, const char* eind, const char* sleutel) {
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

static bool jsonStr(const char* p, const char* eind, const char* sleutel,
                    char* uit, size_t max) {
  const char* r = jsonVeld(p, eind, sleutel);
  if (r == nullptr || r >= eind || *r != '"') return false;
  r++;
  size_t n = 0;
  while (r < eind && *r != '"' && n + 1 < max) uit[n++] = *r++;
  uit[n] = 0;
  return n > 0;
}

static bool jsonNum(const char* p, const char* eind, const char* sleutel, long* uit) {
  const char* r = jsonVeld(p, eind, sleutel);
  if (r == nullptr || r >= eind) return false;
  char* e = nullptr;
  long v = strtol(r, &e, 10);
  if (e == r) return false;
  *uit = v;
  return true;
}

// ---------------------------------------------------------- invoer afgrenzen

/* Wat een naam, host, community of OID mag bevatten.
 *
 * Zelfde redenering als labelOk() in PacketFilter.cpp: deze tekst komt in het
 * JSON-bestand, in de JSON van de site en in een alarmtekst terecht. Drie
 * plaatsen met elk hun eigen ontsnappingsregels is drie plaatsen die het eens
 * moeten blijven; de invoer beperken tot wat overal veilig is, is er één. Een
 * aanhalingsteken of backslash in een hostnaam is bovendien geen hostnaam. */
static bool veiligeTekst(const char* s, bool punt_dubbelpunt) {
  if (s == nullptr || *s == 0) return false;
  for (const char* p = s; *p; p++) {
    char c = *p;
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '-' || c == '_';
    if (!ok && punt_dubbelpunt) ok = (c == '.' || c == ':');
    if (!ok) return false;
  }
  return true;
}

// --------------------------------------------------------- sleutels inlezen

static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int hexNaar(const char* txt, uint8_t* uit, int max) {
  int n = 0;
  for (const char* p = txt; *p; p += 2) {
    int hi = hexVal(p[0]);
    int lo = p[1] ? hexVal(p[1]) : -1;
    if (hi < 0 || lo < 0 || n >= max) return -1;
    uit[n++] = (uint8_t)((hi << 4) | lo);
  }
  return n;
}

/* Base64 met de hand, om dezelfde reden als in PacketFilter.cpp: MeshCore
 * brengt er een mee, maar die hangt aan de chat-helpers die een repeater niet
 * bouwt, en een bibliotheek toevoegen aan een image die al tegen de
 * partitiegrens zit is een slechte ruil voor dertig regels. */
static int b64Val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static int b64Naar(const char* src, uint8_t* uit, int max) {
  int acc = 0, bits = 0, n = 0;
  for (const char* p = src; *p; p++) {
    if (*p == '=' || *p == '\r' || *p == '\n' || *p == ' ') continue;
    int v = b64Val(*p);
    if (v < 0) return -1;
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (n >= max) return -1;
      uit[n++] = (uint8_t)((acc >> bits) & 0xFF);
    }
  }
  return n;
}

/* Wat iemand mag intypen als meldkanaal, en wat het wordt:
 *
 *   #naam      een hashtag-kanaal: de sleutel is de eerste 16 byte van
 *              sha256("#naam"). Geen eigen sleutel, iedereen die de naam kent
 *              kan meelezen -- en dat is precies de bedoeling voor observers.
 *              Zie docs/companion_protocol.md onder "Hashtag Channels".
 *   <base64>   een gewone kanaalsleutel zoals clients hem tonen, 16 of 32 byte.
 *              "izOH6cXN6mrJ5e26oRXNcg==" is het standaard publieke kanaal.
 *   <hex>      dezelfde sleutel in hex, 32 of 64 tekens.
 *
 * `why` krijgt bij false de reden, zodat de CLI iets zinnigs kan antwoorden. */
static bool kanaalZet(const char* arg, const char** why) {
  if (arg == nullptr || *arg == 0) { *why = "leeg"; return false; }

  if (arg[0] == '#') {
    if (strlen(arg) >= IPM_CHAN_MAX) { *why = "naam te lang"; return false; }
    uint8_t h[32];
    mesh::Utils::sha256(h, sizeof(h), (const uint8_t*)arg, strlen(arg));
    memset(_ch_secret, 0, sizeof(_ch_secret));
    memcpy(_ch_secret, h, 16);
    _ch_len = 16;
    strncpy(_ch_label, arg, sizeof(_ch_label) - 1);
    _ch_label[sizeof(_ch_label) - 1] = 0;
    return true;
  }

  uint8_t s[40];
  int n = -1;
  size_t len = strlen(arg);
  bool alles_hex = true;
  for (const char* p = arg; *p; p++) if (hexVal(*p) < 0) { alles_hex = false; break; }
  if (alles_hex && (len == 32 || len == 64)) n = hexNaar(arg, s, sizeof(s));
  else n = b64Naar(arg, s, sizeof(s));

  if (n != 16 && n != 32) {
    *why = "sleutel is 16 of 32 byte (base64 of hex), of '#naam'";
    return false;
  }
  memset(_ch_secret, 0, sizeof(_ch_secret));
  memcpy(_ch_secret, s, n);
  _ch_len = (uint8_t)n;
  snprintf(_ch_label, sizeof(_ch_label), "sleutel-%02x%02x", s[0], s[1]);
  return true;
}

// ----------------------------------------------------------------- SNMP/BER

/* OID in puntnotatie naar BER. De eerste twee getallen gaan samen in één byte
 * (40*a+b), de rest is base-128 met de hoogste bit als "er volgt nog meer". */
static int oidEncode(const char* txt, uint8_t* uit, int max) {
  unsigned long deel[24];
  int n = 0;
  const char* p = txt;
  while (*p && n < 24) {
    char* e = nullptr;
    unsigned long v = strtoul(p, &e, 10);
    if (e == p) return -1;
    deel[n++] = v;
    p = e;
    if (*p == '.') p++;
    else if (*p != 0) return -1;
  }
  if (n < 2 || deel[0] > 2) return -1;

  int len = 0;
  if (len >= max) return -1;
  uit[len++] = (uint8_t)(deel[0] * 40 + deel[1]);
  for (int i = 2; i < n; i++) {
    unsigned long v = deel[i];
    uint8_t tmp[5];
    int t = 0;
    do { tmp[t++] = (uint8_t)(v & 0x7F); v >>= 7; } while (v && t < 5);
    while (t > 0) {
      if (len >= max) return -1;
      t--;
      uit[len++] = (uint8_t)(tmp[t] | (t ? 0x80 : 0x00));
    }
  }
  return len;
}

/* Een GetRequest bouwen. Alles blijft met opzet onder de 127 byte zodat elke
 * lengte in één byte past; een tweede, lange lengtevorm zou code zijn die
 * alleen draait op de dag dat iemand een absurd lange community invult. */
static int snmpBuild(const IpmEntry &m, uint32_t req_id, uint8_t* uit, int max) {
  uint8_t oid[IPM_OID_MAX];
  int oidlen = oidEncode(m.oid, oid, sizeof(oid));
  if (oidlen <= 0) return -1;
  int clen = (int)strlen(m.comm);
  if (clen > IPM_COMM_MAX - 1) return -1;

  uint8_t vb[80];
  int p = 0;
  if (oidlen + 4 > (int)sizeof(vb)) return -1;
  vb[p++] = 0x06; vb[p++] = (uint8_t)oidlen;
  memcpy(vb + p, oid, oidlen); p += oidlen;
  vb[p++] = 0x05; vb[p++] = 0x00;                 // NULL: wij vragen, zij vullen

  uint8_t pdu[128];
  int s = 0;
  pdu[s++] = 0x02; pdu[s++] = 0x04;
  pdu[s++] = (uint8_t)(req_id >> 24); pdu[s++] = (uint8_t)(req_id >> 16);
  pdu[s++] = (uint8_t)(req_id >> 8);  pdu[s++] = (uint8_t)(req_id);
  pdu[s++] = 0x02; pdu[s++] = 0x01; pdu[s++] = 0x00;   // error-status
  pdu[s++] = 0x02; pdu[s++] = 0x01; pdu[s++] = 0x00;   // error-index
  if (s + p + 4 > (int)sizeof(pdu) || p + 2 > 127) return -1;
  pdu[s++] = 0x30; pdu[s++] = (uint8_t)(p + 2);        // varbind-lijst
  pdu[s++] = 0x30; pdu[s++] = (uint8_t)p;              // één varbind
  memcpy(pdu + s, vb, p); s += p;

  uint8_t body[160];
  int b = 0;
  body[b++] = 0x02; body[b++] = 0x01;
  body[b++] = (m.snmp_ver == 1) ? 0x00 : 0x01;         // 0 = v1, 1 = v2c
  body[b++] = 0x04; body[b++] = (uint8_t)clen;
  memcpy(body + b, m.comm, clen); b += clen;
  if (s > 127 || b + s + 2 > (int)sizeof(body)) return -1;
  body[b++] = 0xA0; body[b++] = (uint8_t)s;            // GetRequest-PDU
  memcpy(body + b, pdu, s); b += s;

  if (b > 127 || b + 2 > max) return -1;
  int t = 0;
  uit[t++] = 0x30; uit[t++] = (uint8_t)b;
  memcpy(uit + t, body, b); t += b;
  return t;
}

struct Tlv { uint8_t tag; const uint8_t* val; int len; const uint8_t* next; };

static bool tlvRead(const uint8_t* p, const uint8_t* eind, Tlv* t) {
  if (eind - p < 2) return false;
  t->tag = *p++;
  int len = *p++;
  if (len & 0x80) {
    int nb = len & 0x7F;
    if (nb == 0 || nb > 4 || eind - p < nb) return false;
    len = 0;
    for (int i = 0; i < nb; i++) len = (len << 8) | *p++;
  }
  if (len < 0 || eind - p < len) return false;
  t->val = p; t->len = len; t->next = p + len;
  return true;
}

static unsigned long tlvUint(const Tlv &t) {
  unsigned long v = 0;
  for (int i = 0; i < t.len && i < 8; i++) v = (v << 8) | t.val[i];
  return v;
}

static void snmpWaardeTekst(const Tlv &v, char* uit, size_t max) {
  switch (v.tag) {
    case 0x02:    // INTEGER
    case 0x41:    // Counter32
    case 0x42:    // Gauge32 / Unsigned32
    case 0x46:    // Counter64
      snprintf(uit, max, "%lu", tlvUint(v));
      return;
    case 0x43: {  // TimeTicks, honderdsten van een seconde
      unsigned long t = tlvUint(v) / 100;
      snprintf(uit, max, "%lud%02lu:%02lu:%02lu", t / 86400,
               (t / 3600) % 24, (t / 60) % 60, t % 60);
      return;
    }
    case 0x40:    // IpAddress
      if (v.len == 4) {
        snprintf(uit, max, "%u.%u.%u.%u", v.val[0], v.val[1], v.val[2], v.val[3]);
        return;
      }
      break;
    case 0x04: {  // OCTET STRING
      size_t n = 0;
      for (int i = 0; i < v.len && n + 1 < max; i++) {
        uint8_t c = v.val[i];
        uit[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
      }
      uit[n] = 0;
      return;
    }
    case 0x05: snprintf(uit, max, "(null)"); return;
    case 0x80: snprintf(uit, max, "geen zo'n OID"); return;
    case 0x81: snprintf(uit, max, "geen zo'n instantie"); return;
    case 0x82: snprintf(uit, max, "einde van de MIB"); return;
    default: break;
  }
  snprintf(uit, max, "type 0x%02x, %d byte", v.tag, v.len);
}

/* Het antwoord uitpakken. true = dit was ONS antwoord (de request-id klopt);
 * `uit` krijgt dan de waarde of de foutmelding van de agent. */
static bool snmpParse(const uint8_t* buf, int len, uint32_t req_id,
                      char* uit, size_t max) {
  const uint8_t* eind = buf + len;
  Tlv msg, t;
  if (!tlvRead(buf, eind, &msg) || msg.tag != 0x30) return false;

  const uint8_t* p = msg.val;
  const uint8_t* me = msg.val + msg.len;
  if (!tlvRead(p, me, &t) || t.tag != 0x02) return false;   // version
  p = t.next;
  if (!tlvRead(p, me, &t) || t.tag != 0x04) return false;   // community
  p = t.next;
  if (!tlvRead(p, me, &t) || t.tag != 0xA2) return false;   // GetResponse-PDU

  const uint8_t* q = t.val;
  const uint8_t* qe = t.val + t.len;
  Tlv u;
  if (!tlvRead(q, qe, &u) || u.tag != 0x02) return false;
  if ((uint32_t)tlvUint(u) != req_id) return false;         // niet van ons
  q = u.next;
  if (!tlvRead(q, qe, &u) || u.tag != 0x02) return false;
  unsigned long fout = tlvUint(u);
  q = u.next;
  if (!tlvRead(q, qe, &u) || u.tag != 0x02) return false;   // error-index
  q = u.next;

  if (fout != 0) {
    snprintf(uit, max, "agent-fout %lu", fout);
    return true;
  }

  Tlv vbl, vb, oid, val;
  if (!tlvRead(q, qe, &vbl) || vbl.tag != 0x30) return false;
  if (!tlvRead(vbl.val, vbl.val + vbl.len, &vb) || vb.tag != 0x30) return false;
  if (!tlvRead(vb.val, vb.val + vb.len, &oid) || oid.tag != 0x06) return false;
  if (!tlvRead(oid.next, vb.val + vb.len, &val)) return false;
  snmpWaardeTekst(val, uit, max);
  return true;
}

// ------------------------------------------------------------------- sockets

static void sockSluit() {
  if (_sock >= 0) { close(_sock); _sock = -1; }
}

static bool sockNonBlocking(int s) {
  int fl = fcntl(s, F_GETFL, 0);
  if (fl < 0) return false;
  return fcntl(s, F_SETFL, fl | O_NONBLOCK) == 0;
}

/* ICMP-echo met de hand. Eén sendto() en daarna elke lusronde hoogstens een
 * paar recvfrom()'s die meteen terugkeren -- de radio merkt er niets van. */
static bool pingStart(uint32_t ip) {
  _sock = socket(AF_INET, SOCK_RAW, IP_PROTO_ICMP);
  if (_sock < 0) return false;
  if (!sockNonBlocking(_sock)) { sockSluit(); return false; }

  uint8_t pak[sizeof(struct icmp_echo_hdr) + IPM_PING_DATA];
  struct icmp_echo_hdr* h = (struct icmp_echo_hdr*)pak;
  ICMPH_TYPE_SET(h, ICMP_ECHO);
  ICMPH_CODE_SET(h, 0);
  h->chksum = 0;
  h->id = htons(_ident);
  h->seqno = htons(++_seq);
  for (int i = 0; i < IPM_PING_DATA; i++) {
    pak[sizeof(struct icmp_echo_hdr) + i] = (uint8_t)('a' + (i % 26));
  }
  h->chksum = inet_chksum(pak, sizeof(pak));

  struct sockaddr_in naar;
  memset(&naar, 0, sizeof(naar));
  naar.sin_family = AF_INET;
  naar.sin_addr.s_addr = ip;
  naar.sin_port = 0;
  int n = sendto(_sock, pak, sizeof(pak), 0, (struct sockaddr*)&naar, sizeof(naar));
  if (n != (int)sizeof(pak)) { sockSluit(); return false; }
  return true;
}

/* 0 = nog niets, 1 = ons antwoord binnen. Een raw socket krijgt ALLE ICMP van
 * de node te zien -- ook verkeer van andere sockets en van de buren -- dus
 * filteren op afzender, id en volgnummer is hier geen netheid maar noodzaak. */
static int pingPoll(uint32_t ip) {
  for (int ronde = 0; ronde < 4; ronde++) {
    uint8_t rb[128];
    struct sockaddr_in van;
    socklen_t vl = sizeof(van);
    int n = recvfrom(_sock, rb, sizeof(rb), 0, (struct sockaddr*)&van, &vl);
    if (n < 0) return 0;                       // EWOULDBLOCK: niets te halen
    if (n < (int)sizeof(struct ip_hdr)) continue;
    struct ip_hdr* iph = (struct ip_hdr*)rb;
    int hlen = IPH_HL(iph) * 4;
    if (hlen < 20 || n < hlen + (int)sizeof(struct icmp_echo_hdr)) continue;
    struct icmp_echo_hdr* h = (struct icmp_echo_hdr*)(rb + hlen);
    if (ICMPH_TYPE(h) != ICMP_ER) continue;
    if (ntohs(h->id) != _ident || ntohs(h->seqno) != _seq) continue;
    if (van.sin_addr.s_addr != ip) continue;
    return 1;
  }
  return 0;
}

static bool snmpStart(const IpmEntry &m, uint32_t ip) {
  uint8_t pak[180];
  _req_id = (esp_random() & 0x3FFFFFFFu) | 1u;
  int n = snmpBuild(m, _req_id, pak, sizeof(pak));
  if (n <= 0) return false;

  _sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (_sock < 0) return false;
  if (!sockNonBlocking(_sock)) { sockSluit(); return false; }

  struct sockaddr_in naar;
  memset(&naar, 0, sizeof(naar));
  naar.sin_family = AF_INET;
  naar.sin_addr.s_addr = ip;
  naar.sin_port = htons(IPM_SNMP_PORT);
  if (sendto(_sock, pak, n, 0, (struct sockaddr*)&naar, sizeof(naar)) != n) {
    sockSluit();
    return false;
  }
  return true;
}

static int snmpPoll(uint32_t ip, char* uit, size_t max) {
  for (int ronde = 0; ronde < 2; ronde++) {
    uint8_t rb[512];
    struct sockaddr_in van;
    socklen_t vl = sizeof(van);
    int n = recvfrom(_sock, rb, sizeof(rb), 0, (struct sockaddr*)&van, &vl);
    if (n < 0) return 0;
    if (van.sin_addr.s_addr != ip) continue;
    if (snmpParse(rb, n, _req_id, uit, max)) return 1;
  }
  return 0;
}

// ---------------------------------------------------------------------- DNS

static void ipmDnsGevonden(const char* naam, const ip_addr_t* adres, void* arg) {
  (void)naam; (void)arg;
  _dns_ip = (adres != nullptr && IP_IS_V4(adres)) ? ip4_addr_get_u32(ip_2_ip4(adres)) : 0;
  _dns_klaar = true;
}

/* Draait IN de tcpip-thread. dns_gethostbyname() hoort daar thuis en nergens
 * anders; WiFi.hostByName() roept hem vanuit de Arduino-taak aan en wacht er
 * dan tot vijftien seconden op, en die vijftien seconden zijn precies wat deze
 * module niet mag kosten. */
static void ipmDnsStart(void* ctx) {
  (void)ctx;
  ip_addr_t adres;
  err_t e = dns_gethostbyname(_dns_naam, &adres, ipmDnsGevonden, nullptr);
  if (e == ERR_OK) {
    _dns_ip = IP_IS_V4(&adres) ? ip4_addr_get_u32(ip_2_ip4(&adres)) : 0;
    _dns_klaar = true;
  } else if (e != ERR_INPROGRESS) {
    _dns_ip = 0;
    _dns_klaar = true;
  }
}

// ------------------------------------------------------------ monitors zoeken

static int monVind(const char* wie) {
  if (wie == nullptr || *wie == 0) return -1;
  /* Een getal is het volgnummer uit 'ipmon list'. Handig over de mesh-CLI,
   * waar een lange naam intypen airtime kost. */
  bool cijfers = true;
  for (const char* p = wie; *p; p++) if (*p < '0' || *p > '9') { cijfers = false; break; }
  if (cijfers) {
    int n = atoi(wie);
    if (n >= 1 && n <= _count) return n - 1;
    return -1;
  }
  for (int i = 0; i < _count; i++) {
    if (strcasecmp(_mon[i].naam, wie) == 0) return i;
  }
  return -1;
}

// ------------------------------------------------------------------- alarmen

/* Eén melding de deur uit, langs de wegen die voor deze monitor gelden.
 * Geeft terug hoeveel wegen het echt gehaald hebben. */
static int alarmBezorg(uint8_t dst, const char* naam, const char* host,
                       bool hersteld, const char* tekst) {
  uint8_t weg = (dst == IPM_DST_GLOBAAL) ? _dst : dst;
  int gelukt = 0;

  uint8_t via = ALOG_VIA_NIET;           // voor de meldingenlijst op de beheerpagina
  if ((weg & IPM_DST_CONTACT) && _dm_len > 0 && _dm_fn != nullptr) {
    if (_dm_fn(_dm_pfx, _dm_len, tekst)) { gelukt++; via |= ALOG_VIA_DM; }
  }
  if ((weg & IPM_DST_KANAAL) && _ch_len > 0 && _chan_fn != nullptr) {
    if (_chan_fn(_ch_secret, _ch_len, tekst)) { gelukt++; via |= ALOG_VIA_KANAAL; }
  }
  /* In de RAM-ring, niet naar flash: zie AlertLog.h. Ook een melding die nergens
   * heen ging komt erin (via = niet), want dat is precies wat iemand wil weten. */
  alog_add(ALOG_IPMON, naam, tekst, hersteld, via, millis());
  /* De derde weg telt niet mee in `gelukt`: die is er voor wie al een kanaal
   * naar buiten heeft (MQTT) en zegt niets over bereikbaarheid in de mesh. */
  if (_alert_cb) _alert_cb(naam, host, hersteld, tekst);
  return gelukt;
}

static void alarmLoop() {
  unsigned long nu = millis();
  if (_laatste_alarm != 0 && nu - _laatste_alarm < IPM_ALERT_GAP_MS) return;

  for (int i = 0; i < _count; i++) {
    IpmEntry &m = _mon[i];
    if (!m.alarm_pending && !m.herstel_pending) continue;

    /* Een herstelmelding mag nooit door de dedup vallen: zonder die melding
     * blijft het laatste wat iemand hoorde een storing die al voorbij is. */
    if (!m.herstel_pending && m.alarm_ts != 0 && nu - m.alarm_ts < IPM_ALERT_DEDUP_MS) {
      m.alarm_pending = false;
      continue;
    }

    bool hersteld = m.herstel_pending;
    m.alarm_pending = false;
    m.herstel_pending = false;
    m.alarm_ts = nu;
    _laatste_alarm = nu;
    _alarmen++;

    char tekst[IPM_ALERT_TEXT_MAX];
    if (hersteld) {
      snprintf(tekst, sizeof(tekst), "%s (%s) is weer bereikbaar", m.naam, m.host);
    } else {
      snprintf(tekst, sizeof(tekst), "%s (%s) antwoordt niet - %ux op rij (%s)",
               m.naam, m.host, (unsigned)m.fouten,
               m.waarde[0] ? m.waarde : "geen antwoord");
    }
    Serial.printf("IpMonitor: %s\n", tekst);
    if (alarmBezorg(m.dst, m.naam, m.host, hersteld, tekst) == 0) {
      /* Nergens heen gegaan. Geen stilte maken daarvan: de teller staat in
       * 'ipmon', zodat "er was niets aan de hand" te onderscheiden is van
       * "er was geen bestemming ingesteld" of "het pakket kon niet weg". */
      _niet_bezorgd++;
    }
    return;           // hoogstens één per ronde; de rest wacht een lus
  }
}

// ---------------------------------------------------------- de meting rond

static void probeKlaar(bool ok, const char* tekst) {
  if (_cur < 0 || _cur >= _count) { _state = IPS_IDLE; sockSluit(); return; }
  IpmEntry &m = _mon[_cur];
  unsigned long nu = millis();

  sockSluit();
  _state = IPS_IDLE;
  m.volgende = nu + (unsigned long)m.interval * 1000UL;

  if (ok) {
    m.n_ok++;
    m.laatste_ok = nu;
    m.ooit_ok = true;
    m.rtt = (uint16_t)(nu - _probe_start);
    if (tekst) { strncpy(m.waarde, tekst, sizeof(m.waarde) - 1); m.waarde[sizeof(m.waarde) - 1] = 0; }
    bool was_weg = (m.uitslag == IPM_WEG);
    m.uitslag = IPM_OP;
    m.fouten = 0;
    if (was_weg) m.herstel_pending = true;
    return;
  }

  m.n_fout++;
  if (m.fouten < 0xFFFF) m.fouten++;
  if (tekst) { strncpy(m.waarde, tekst, sizeof(m.waarde) - 1); m.waarde[sizeof(m.waarde) - 1] = 0; }
  if (m.fouten >= _drempel) {
    bool nieuw = (m.uitslag != IPM_WEG);
    m.uitslag = IPM_WEG;
    if (nieuw) {
      m.alarm_pending = true;
    } else if (m.alarm_ts != 0 && nu - m.alarm_ts >= IPM_ALERT_REPEAT_MS) {
      m.alarm_pending = true;    // nog steeds weg: eens per half uur herhalen
    }
  }
}

static void probeStart(int i, uint32_t ip) {
  IpmEntry &m = _mon[i];
  _cur = i;
  _probe_start = millis();
  if (m.soort == IPM_SNMP) {
    if (!snmpStart(m, ip)) { probeKlaar(false, "snmp niet te versturen"); return; }
    _state = IPS_SNMP;
    _deadline = millis() + IPM_SNMP_TIMEOUT_MS;
  } else {
    if (!pingStart(ip)) { probeKlaar(false, "ping niet te versturen"); return; }
    _state = IPS_PING;
    _deadline = millis() + IPM_PING_TIMEOUT_MS;
  }
}

static void rondeStart(int i) {
  IpmEntry &m = _mon[i];
  _cur = i;
  _laatste = i;

  /* Een kaal IP-adres hoeft niet door DNS. Scheelt een lookup per ronde en
   * werkt ook als de DNS-server zelf het apparaat is dat weg is. */
  IPAddress lit;
  if (lit.fromString(m.host)) {
    m.ip = (uint32_t)lit;
    m.ip_ts = millis();
    probeStart(i, m.ip);
    return;
  }
  if (m.ip != 0 && millis() - m.ip_ts < IPM_DNS_TTL_MS) {
    probeStart(i, m.ip);
    return;
  }

  strncpy(_dns_naam, m.host, sizeof(_dns_naam) - 1);
  _dns_naam[sizeof(_dns_naam) - 1] = 0;
  _dns_klaar = false;
  _dns_ip = 0;
  if (tcpip_try_callback(ipmDnsStart, nullptr) != ERR_OK) {
    /* De mailbox van de tcpip-thread zat vol. Geen storing van het apparaat,
     * dus ook geen fout tellen: gewoon een ronde later opnieuw. */
    _state = IPS_IDLE;
    m.volgende = millis() + 2000UL;
    return;
  }
  _state = IPS_DNS;
  _deadline = millis() + IPM_DNS_TIMEOUT_MS;
}

static void probeAfbreken() {
  sockSluit();
  _state = IPS_IDLE;
  _cur = -1;
}

// -------------------------------------------------------------------- publiek

void ipm_set_alert_cb(IpmAlertFn fn) { _alert_cb = fn; }
void ipm_set_senders(IpmDmFn dm, IpmChanFn chan) { _dm_fn = dm; _chan_fn = chan; }

bool ipm_enabled() { return _enabled && !_disarmed; }
int  ipm_count()   { return _count; }

int ipm_down_count() {
  int n = 0;
  for (int i = 0; i < _count; i++) if (_mon[i].aan && _mon[i].uitslag == IPM_WEG) n++;
  return n;
}

static void monDefaults(IpmEntry &m) {
  memset(&m, 0, sizeof(m));
  m.interval = IPM_IV_DEFAULT;
  m.soort = IPM_PING;
  m.snmp_ver = 2;
  m.dst = IPM_DST_GLOBAAL;
  m.aan = true;
  m.uitslag = IPM_ONBEKEND;
  strcpy(m.comm, "public");
  strcpy(m.oid, "1.3.6.1.2.1.1.3.0");      // sysUpTime.0
}

static void ipmLoad() {
  if (_fs == nullptr || !_fs->exists(IPM_FILE)) return;
  fs::File f = _fs->open(IPM_FILE, "r");
  if (!f) return;
  size_t n = f.size();
  if (n == 0 || n > 4096) { f.close(); return; }
  char* buf = (char*)malloc(n + 1);
  if (buf == nullptr) { f.close(); return; }
  size_t gelezen = f.read((uint8_t*)buf, n);
  buf[gelezen] = 0;
  f.close();

  _loading = true;
  const char* eind = buf + gelezen;
  long v = 0;

  /* ZOEKEN BUITEN DE LIJST, en dat is geen netheid.
   *
   * jsonVeld() pakt de eerste `"sleutel"` die hij tegenkomt, en een WAARDE in
   * de monitorlijst is ook een stuk tekst tussen aanhalingstekens. Een monitor
   * die iemand `on` noemt staat in het bestand als "n":"on" -- en dat is, voor
   * een zoeker die de hele buffer afloopt, niet te onderscheiden van de vlag
   * "on":1 die helemaal achteraan staat. Het gevolg zou zijn dat die ene naam
   * de bewaking bij elke herstart uitzet, en niemand die daarop komt.
   *
   * De globale velden staan vóór de lijst en de vlag erna, dus zoeken we ze
   * ook daar: `kop` is alles tot "mon", `staart` alles na de afsluitende haak.
   * Een naam kan dan niet meer meespelen als instelling. */
  const char* lijst = strstr(buf, "\"mon\"");
  const char* kop = (lijst != nullptr) ? lijst : eind;
  const char* staart = eind;
  if (lijst != nullptr) {
    const char* sluit = strchr(lijst, ']');
    if (sluit != nullptr) staart = sluit + 1;
  }

  if (jsonNum(buf, kop, "fails", &v) && v >= 1 && v <= IPM_FAILS_MAX) _drempel = (uint8_t)v;
  if (jsonNum(buf, kop, "dst", &v) && v >= IPM_DST_CONTACT && v <= IPM_DST_BEIDE) _dst = (uint8_t)v;

  char tekst[80];
  if (jsonStr(buf, kop, "dm", tekst, sizeof(tekst))) {
    int n = hexNaar(tekst, _dm_pfx, sizeof(_dm_pfx));
    _dm_len = (n > 0) ? (uint8_t)n : 0;
  }
  if (jsonStr(buf, kop, "ch", tekst, sizeof(tekst))) {
    uint8_t s[40];
    int n = hexNaar(tekst, s, sizeof(s));
    if (n == 16 || n == 32) {
      memset(_ch_secret, 0, sizeof(_ch_secret));
      memcpy(_ch_secret, s, n);
      _ch_len = (uint8_t)n;
    }
  }
  if (_ch_len > 0 && jsonStr(buf, kop, "chn", tekst, IPM_CHAN_MAX)) {
    strncpy(_ch_label, tekst, sizeof(_ch_label) - 1);
    _ch_label[sizeof(_ch_label) - 1] = 0;
  }

  if (lijst != nullptr) {
    const char* p = strchr(lijst, '[');
    while (p != nullptr && p < eind && _count < IPM_MAX) {
      const char* o = strchr(p, '{');
      if (o == nullptr) break;
      const char* c = strchr(o, '}');
      if (c == nullptr) break;              // afgebroken bestand: de rest laten
      IpmEntry m;
      monDefaults(m);
      char naam[IPM_NAME_MAX], host[IPM_HOST_MAX];
      if (jsonStr(o, c, "n", naam, sizeof(naam)) &&
          jsonStr(o, c, "h", host, sizeof(host)) &&
          veiligeTekst(naam, true) && veiligeTekst(host, true)) {
        strcpy(m.naam, naam);
        strcpy(m.host, host);
        if (jsonNum(o, c, "k", &v)) m.soort = (v == IPM_SNMP) ? IPM_SNMP : IPM_PING;
        if (jsonNum(o, c, "iv", &v) && v >= IPM_IV_MIN && v <= IPM_IV_MAX) m.interval = (uint16_t)v;
        if (jsonNum(o, c, "en", &v)) m.aan = (v != 0);
        if (jsonNum(o, c, "d", &v) && v >= 0 && v <= IPM_DST_NERGENS) m.dst = (uint8_t)v;
        if (jsonNum(o, c, "sv", &v)) m.snmp_ver = (v == 1) ? 1 : 2;
        char tmp[IPM_OID_MAX];
        if (jsonStr(o, c, "c", tmp, IPM_COMM_MAX) && veiligeTekst(tmp, true)) strcpy(m.comm, tmp);
        if (jsonStr(o, c, "o", tmp, sizeof(tmp)) && veiligeTekst(tmp, true)) strcpy(m.oid, tmp);
        _mon[_count++] = m;
      }
      p = c + 1;
      while (p < eind && (*p == ' ' || *p == ',')) p++;
      if (p >= eind || *p != '{') break;
      p--;                                   // strchr hieronder vindt hem weer
    }
  }

  /* "on" staat als laatste in het bestand, dus achter de lijst; is het er
   * niet, dan is het bestand afgebroken of heeft iemand de bewaking uitgezet.
   * Beide keren: uit. */
  if (jsonNum(staart, eind, "on", &v) && v != 0) _enabled = true;

  _loading = false;
  free(buf);
}

void ipm_begin(fs::FS &fs, bool armed) {
  _fs = &fs;
  _count = 0;
  _enabled = false;
  _ident = (uint16_t)(esp_random() & 0xFFFF);
  _seq = (uint16_t)(esp_random() & 0xFF);
  ipmLoad();
  if (!armed && _enabled) {
    /* Zelfde afspraak als pf_begin(): geladen, zichtbaar, maar niet actief, en
     * het bestand wordt NIET herschreven -- een schone start handhaaft ze weer.
     * Een node die blijft herstarten hoort geen alarmen de wereld in te
     * sturen over apparaten die het prima doen. */
    _disarmed = true;
  }
  unsigned long nu = millis();
  for (int i = 0; i < _count; i++) _mon[i].volgende = nu + IPM_SETTLE_MS + (unsigned long)i * 500UL;
  _begonnen = true;
  Serial.printf("IpMonitor: %d monitor(s), bewaking %s\n",
                _count, ipm_enabled() ? "aan" : (_disarmed ? "uit (veilige modus)" : "uit"));
}

static volatile bool _proef_web = false;   // 'proef' vanaf de webserver: uit te voeren in de hoofdlus

void ipm_loop() {
  if (!_begonnen) return;

  if (_proef_web) {                         // onafhankelijk van wifi: de melding gaat over LoRa
    _proef_web = false;
    char r[160];
    ipm_command("proef", r, sizeof(r));
    Serial.printf("IpMonitor: proef (vanaf de beheerpagina): %s\n", r);
  }

  if (_dirty && _save_due != 0 && passed(_save_due)) {
    _dirty = false;
    _save_due = 0;
    /* Weigert de brownout-poort, dan blijft de wijziging staan en proberen we het
     * over een minuut opnieuw -- zoals het commentaar bij ipmTouch() al beloofde.
     * Tot 2.19.0 werd de vlag hierboven gewist en de wijziging daarmee stilletjes
     * vergeten tot de volgende wijziging: zichtbaar in de host-test. */
    if (!brn_allow_write("ipmon")) {
      _dirty = true;
      _save_due = millis() + 60000UL;
      if (_save_due == 0) _save_due = 1;
    } else {
      ipmSave();
    }
  }

  if (!ipm_enabled()) { if (_state != IPS_IDLE) probeAfbreken(); return; }
  if (_count == 0) return;

  bool net = (WiFi.status() == WL_CONNECTED);
  if (!net) {
    /* Geen wifi: NIETS tellen. Het verschil tussen "het apparaat is weg" en
     * "wij zijn weg" is vanaf hier niet te zien, en zestien monitors die
     * tegelijk op storing gaan omdat de node zelf van het netwerk viel, is
     * precies het alarm dat niemand nog gelooft. */
    if (_state != IPS_IDLE) probeAfbreken();
    _net_ok = false;
    return;
  }
  if (!_net_ok) {
    _net_ok = true;
    _net_sinds = millis();
    for (int i = 0; i < _count; i++) _mon[i].volgende = _net_sinds + IPM_SETTLE_MS;
  }
  if (millis() - _net_sinds < IPM_SETTLE_MS) return;

  alarmLoop();

  switch (_state) {
    case IPS_IDLE: {
      unsigned long nu = millis();
      for (int k = 1; k <= _count; k++) {
        int i = (_laatste + k) % _count;
        if (!_mon[i].aan) continue;
        if (!passed(_mon[i].volgende)) continue;
        rondeStart(i);
        break;
      }
      break;
    }

    case IPS_DNS: {
      if (_dns_klaar) {
        uint32_t ip = _dns_ip;
        if (ip == 0) { probeKlaar(false, "naam niet op te lossen"); break; }
        if (_cur >= 0 && _cur < _count) { _mon[_cur].ip = ip; _mon[_cur].ip_ts = millis(); }
        probeStart(_cur, ip);
        break;
      }
      if (passed(_deadline)) probeKlaar(false, "DNS gaf geen antwoord");
      break;
    }

    case IPS_PING: {
      uint32_t ip = (_cur >= 0 && _cur < _count) ? _mon[_cur].ip : 0;
      if (pingPoll(ip) == 1) { probeKlaar(true, nullptr); break; }
      if (passed(_deadline)) probeKlaar(false, "geen echo-antwoord");
      break;
    }

    case IPS_SNMP: {
      uint32_t ip = (_cur >= 0 && _cur < _count) ? _mon[_cur].ip : 0;
      char w[IPM_VALUE_MAX];
      if (snmpPoll(ip, w, sizeof(w)) == 1) {
        /* De agent heeft GEANTWOORD, en dat is wat bereikbaarheid betekent.
         * Een verkeerd OID of een foutcode zetten we in de waarde en niet in
         * de uitslag: anders ziet een typefout in een OID eruit als een
         * apparaat dat uitgevallen is, en dan ga je de verkeerde kant op
         * zoeken. */
        probeKlaar(true, w);
        break;
      }
      if (passed(_deadline)) probeKlaar(false, "geen snmp-antwoord");
      break;
    }
  }
}

// ----------------------------------------------------------------- uitvoer

/* "contact+kanaal", "kanaal", "nergens" -- wat er van de bestemming overblijft
 * als je er de ontbrekende adressen en haken van aftrekt. Met opzet toont dit
 * de WERKELIJKE stand en niet de bedoelde: "kanaal aan maar geen sleutel" is
 * precies de fout die je pas merkt als er iets stuk is. */
static void dstTekst(uint8_t dst, char* uit, size_t max) {
  uint8_t weg = (dst == IPM_DST_GLOBAAL) ? _dst : dst;
  bool c = (weg & IPM_DST_CONTACT) && _dm_len > 0;
  bool k = (weg & IPM_DST_KANAAL) && _ch_len > 0;
  if (c && k) snprintf(uit, max, "contact+kanaal");
  else if (c) snprintf(uit, max, "contact");
  else if (k) snprintf(uit, max, "kanaal");
  else snprintf(uit, max, "nergens");
}

static void dmHex(char* uit, size_t max) {
  if (max == 0) return;
  uit[0] = 0;
  for (uint8_t i = 0; i < _dm_len && (size_t)(i * 2 + 3) <= max; i++) {
    snprintf(&uit[i * 2], max - i * 2, "%02x", _dm_pfx[i]);
  }
}

static const char* uitslagTekst(const IpmEntry &m) {
  if (!m.aan) return "uit";
  switch (m.uitslag) {
    case IPM_OP:  return "op";
    case IPM_WEG: return "WEG";
    default:      return "?";
  }
}

void ipm_status_nl(char* uit, size_t max) {
  if (max == 0) return;
  if (_count == 0) {
    snprintf(uit, max, "ipmon: geen monitors ('ipmon add <naam> <host>')");
    return;
  }
  if (!ipm_enabled()) {
    snprintf(uit, max, "ipmon UIT%s - %d monitor(s) ingesteld",
             _disarmed ? " (veilige modus)" : "", _count);
    return;
  }
  int weg = ipm_down_count();
  char dt[20];
  dstTekst(IPM_DST_GLOBAAL, dt, sizeof(dt));
  int p = snprintf(uit, max, "ipmon aan: %d monitor(s), %d weg, drempel %u, %lu alarm(en)"
                             " naar %s%s",
                   _count, weg, (unsigned)_drempel, (unsigned long)_alarmen, dt,
                   _niet_bezorgd ? " (!)" : "");
  if (weg > 0 && (size_t)p < max) {
    p += snprintf(uit + p, max - p, " [");
    for (int i = 0; i < _count && (size_t)p < max; i++) {
      if (_mon[i].aan && _mon[i].uitslag == IPM_WEG) {
        p += snprintf(uit + p, max - p, "%s ", _mon[i].naam);
      }
    }
    if ((size_t)p < max) snprintf(uit + p - 1, max - p + 1, "]");
  }
}

size_t ipm_summary_json(char* out, size_t max, bool detail) {
  char dt[20], hex[IPM_PFX_MAX * 2 + 1];
  dstTekst(IPM_DST_GLOBAAL, dt, sizeof(dt));
  dmHex(hex, sizeof(hex));
  char sl[IPM_CHAN_MAX];
  int p = snprintf(out, max, "{\"on\":%u,\"n\":%d,\"down\":%d,\"fails\":%u,\"alerts\":%lu,"
                             "\"undeliv\":%lu,\"dst\":\"%s\",\"dm\":\"%s\",\"chan\":\"%s\"",
                   ipm_enabled() ? 1u : 0u, _count, ipm_down_count(),
                   (unsigned)_drempel, (unsigned long)_alarmen,
                   (unsigned long)_niet_bezorgd, dt, hex,
                   ipmSchoon(sl, sizeof(sl), _ch_label));
  if (p <= 0 || (size_t)p >= max) return 0;
  if (!detail) {
    if ((size_t)p + 2 >= max) return 0;
    p += snprintf(out + p, max - p, "}");
    return (size_t)p;
  }
  p += snprintf(out + p, max - p, ",\"mon\":[");
  for (int i = 0; i < _count && (size_t)p < max; i++) {
    IpmEntry &m = _mon[i];
    char sn[IPM_NAME_MAX], sh[IPM_HOST_MAX], sw[IPM_VALUE_MAX];
    unsigned long geleden = m.ooit_ok ? (millis() - m.laatste_ok) / 1000UL : 0;
    int n = snprintf(out + p, max - p,
      "%s{\"n\":\"%s\",\"h\":\"%s\",\"k\":%u,\"en\":%u,\"st\":%u,\"f\":%u,"
      "\"rtt\":%u,\"iv\":%u,\"ok\":%lu,\"bad\":%lu,\"ago\":%lu,\"val\":\"%s\"}",
      i ? "," : "", ipmSchoon(sn, sizeof(sn), m.naam),
      ipmSchoon(sh, sizeof(sh), m.host), (unsigned)m.soort, m.aan ? 1u : 0u,
      (unsigned)m.uitslag, (unsigned)m.fouten, (unsigned)m.rtt,
      (unsigned)m.interval, (unsigned long)m.n_ok, (unsigned long)m.n_fout,
      m.ooit_ok ? geleden : 0UL, ipmSchoon(sw, sizeof(sw), m.waarde));
    if (n <= 0 || (size_t)(p + n) >= max) {
      /* Liever eerlijk afgekapt dan een half object: de site kan "trunc" zien
       * en zeggen dat er meer is, een kapotte JSON kan dat niet. */
      p += snprintf(out + p, max - p, "],\"trunc\":1}");
      return ((size_t)p < max) ? (size_t)p : 0;
    }
    p += n;
  }
  if ((size_t)p + 3 >= max) return 0;
  p += snprintf(out + p, max - p, "]}");
  return (size_t)p;
}

// --------------------------------------------------------------------- CLI

static char* nextWord(char** cursor) {
  char* s = *cursor;
  while (*s == ' ' || *s == '\t') s++;
  if (*s == 0) { *cursor = s; return NULL; }
  char* start = s;
  while (*s && *s != ' ' && *s != '\t') s++;
  if (*s) { *s = 0; s++; }
  *cursor = s;
  return start;
}

static void monRegel(int i, char* uit, size_t max) {
  IpmEntry &m = _mon[i];
  char dt[20];
  dstTekst(m.dst, dt, sizeof(dt));
  int p = snprintf(uit, max, "%d %s %s %s %s iv=%us fout=%u ok=%lu/%lu via=%s",
                   i + 1, m.naam, m.host, (m.soort == IPM_SNMP) ? "snmp" : "ping",
                   uitslagTekst(m), (unsigned)m.interval, (unsigned)m.fouten,
                   (unsigned long)m.n_ok, (unsigned long)(m.n_ok + m.n_fout), dt);
  if (m.ooit_ok && p > 0 && (size_t)p < max) {
    p += snprintf(uit + p, max - p, " laatst=%lus rtt=%ums",
                  (millis() - m.laatste_ok) / 1000UL, (unsigned)m.rtt);
  }
  if (m.waarde[0] && p > 0 && (size_t)p < max) {
    snprintf(uit + p, max - p, " [%s]", m.waarde);
  }
}

bool ipm_command(const char* rest, char* reply, size_t reply_max) {
  char buf[192];
  strncpy(buf, rest ? rest : "", sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  char* cursor = buf;
  char* w = nextWord(&cursor);

  if (w == NULL) {                                     // kaal 'ipmon'
    ipm_status_nl(reply, reply_max);
    return true;
  }

  // ------------------------------------------------- bewaking aan/uit
  if (strcmp(w, "on") == 0 || strcmp(w, "aan") == 0) {
    char* a = nextWord(&cursor);
    if (a == NULL) {
      _enabled = true;
      _disarmed = false;    // wie dit intypt heeft beslist dat de node gezond is
      ipmTouch();
      ipm_status_nl(reply, reply_max);
      return true;
    }
    int i = monVind(a);
    if (i < 0) { snprintf(reply, reply_max, "Err - geen monitor '%s'", a); return true; }
    _mon[i].aan = true;
    _mon[i].volgende = millis() + 1000UL;
    ipmTouch();
    snprintf(reply, reply_max, "OK - %s aan", _mon[i].naam);
    return true;
  }

  if (strcmp(w, "off") == 0 || strcmp(w, "uit") == 0) {
    char* a = nextWord(&cursor);
    if (a == NULL) {
      _enabled = false;
      probeAfbreken();
      ipmTouch();
      snprintf(reply, reply_max, "OK - ipmon uit, %d monitor(s) blijven staan", _count);
      return true;
    }
    int i = monVind(a);
    if (i < 0) { snprintf(reply, reply_max, "Err - geen monitor '%s'", a); return true; }
    _mon[i].aan = false;
    _mon[i].uitslag = IPM_ONBEKEND;
    _mon[i].fouten = 0;
    ipmTouch();
    snprintf(reply, reply_max, "OK - %s uit", _mon[i].naam);
    return true;
  }

  // ------------------------------------------------------------- list
  if (strcmp(w, "list") == 0 || strcmp(w, "lijst") == 0) {
    if (_count == 0) { snprintf(reply, reply_max, "geen monitors"); return true; }
    /* De volle tabel gaat ALTIJD naar Serial -- daar past ze -- en de reply
     * krijgt één pagina. Over de mesh is een antwoord nu eenmaal zo lang als
     * één pakket; een lijst die stilletjes afkapt zonder te zeggen hoeveel er
     * nog was, stuurt iemand met verkeerde informatie het dak op. Zeggen
     * hoeveel er volgt en hoe je het opvraagt is één extra zin en lost het op. */
    char* pg = nextWord(&cursor);
    int pagina = (pg != NULL) ? atoi(pg) : 1;
    if (pagina < 1) pagina = 1;
    int eerste = (pagina - 1) * IPM_LIST_PAGE;
    if (eerste >= _count) {
      snprintf(reply, reply_max, "Err - pagina %d bestaat niet (%d monitors)", pagina, _count);
      return true;
    }

    Serial.println("IpMonitor: nr naam host soort uitslag");
    for (int i = 0; i < _count; i++) {
      char regel[200];
      monRegel(i, regel, sizeof(regel));
      Serial.printf("  %s\n", regel);
    }

    size_t used = 0;
    reply[0] = 0;
    int laatste = eerste + IPM_LIST_PAGE;
    if (laatste > _count) laatste = _count;
    for (int i = eerste; i < laatste; i++) {
      char kort[48];
      int n = snprintf(kort, sizeof(kort), "%s%d:%s=%s", used ? " " : "",
                       i + 1, _mon[i].naam, uitslagTekst(_mon[i]));
      if (n > 0 && used + (size_t)n < reply_max - 30) {
        memcpy(reply + used, kort, (size_t)n + 1);
        used += (size_t)n;
      } else {
        laatste = i;        // paste niet meer: eerlijk zeggen waar we stopten
        break;
      }
    }
    if (laatste < _count) {
      snprintf(reply + used, reply_max - used, " (%d-%d van %d, 'ipmon list %d')",
               eerste + 1, laatste, _count, pagina + 1);
    } else {
      snprintf(reply + used, reply_max - used, " [%d]", _count);
    }
    return true;
  }

  // ------------------------------------------- bestemming: contact (DM)
  if (strcmp(w, "dest") == 0 || strcmp(w, "contact") == 0) {
    char* a = nextWord(&cursor);
    char hex[IPM_PFX_MAX * 2 + 1];
    if (a == NULL) {
      dmHex(hex, sizeof(hex));
      snprintf(reply, reply_max, "contact %s", _dm_len ? hex : "uit");
      return true;
    }
    if (strcmp(a, "uit") == 0 || strcmp(a, "off") == 0) {
      _dm_len = 0;
      ipmTouch();
      snprintf(reply, reply_max, "OK - contact uit");
      return true;
    }
    uint8_t pfx[IPM_PFX_MAX];
    int n = hexNaar(a, pfx, sizeof(pfx));
    if (n <= 0 || (strlen(a) & 1)) {
      snprintf(reply, reply_max, "Err - hex sleutelprefix, 1..%d bytes, of 'uit'", IPM_PFX_MAX);
      return true;
    }
    memcpy(_dm_pfx, pfx, n);
    _dm_len = (uint8_t)n;
    ipmTouch();
    dmHex(hex, sizeof(hex));
    snprintf(reply, reply_max, "OK - contact %s", hex);
    return true;
  }

  // ------------------------------------------ bestemming: groepskanaal
  if (strcmp(w, "kanaal") == 0 || strcmp(w, "chan") == 0) {
    char* a = nextWord(&cursor);
    if (a == NULL) {
      snprintf(reply, reply_max, "kanaal %s%s", _ch_len ? _ch_label : "uit",
               _ch_len ? ((_ch_len == 16) ? " (16B)" : " (32B)") : "");
      return true;
    }
    if (strcmp(a, "uit") == 0 || strcmp(a, "off") == 0) {
      _ch_len = 0;
      _ch_label[0] = 0;
      ipmTouch();
      snprintf(reply, reply_max, "OK - kanaal uit");
      return true;
    }
    const char* why = "";
    if (!kanaalZet(a, &why)) { snprintf(reply, reply_max, "Err - %s", why); return true; }
    ipmTouch();
    snprintf(reply, reply_max, "OK - kanaal %s (%u byte sleutel)", _ch_label, (unsigned)_ch_len);
    return true;
  }

  // ----------------------------------------- welke weg: globaal of per monitor
  if (strcmp(w, "via") == 0) {
    char* a = nextWord(&cursor);
    char* b = nextWord(&cursor);
    char dt[20];
    if (a == NULL) {
      dstTekst(IPM_DST_GLOBAAL, dt, sizeof(dt));
      snprintf(reply, reply_max, "via %s (werkelijk: %s)",
               (_dst == IPM_DST_BEIDE) ? "beide" :
               (_dst == IPM_DST_CONTACT) ? "contact" :
               (_dst == IPM_DST_KANAAL) ? "kanaal" : "nergens", dt);
      return true;
    }
    /* 'ipmon via <woord>' zet de globale stand; 'ipmon via <naam> <woord>' die
     * van één monitor. Het tweede woord maakt het verschil, en zonder dat
     * woord is het eerste nooit een monitornaam -- anders zou 'ipmon via nas'
     * stilletjes de globale stand op iets onbedoelds zetten. */
    const char* woord = (b != NULL) ? b : a;
    uint8_t v;
    if (strcmp(woord, "contact") == 0) v = IPM_DST_CONTACT;
    else if (strcmp(woord, "kanaal") == 0) v = IPM_DST_KANAAL;
    else if (strcmp(woord, "beide") == 0) v = IPM_DST_BEIDE;
    else if (strcmp(woord, "nergens") == 0 || strcmp(woord, "geen") == 0) v = 0xFF;
    else if (b != NULL && strcmp(woord, "globaal") == 0) v = IPM_DST_GLOBAAL;
    else {
      snprintf(reply, reply_max, "Err - 'ipmon via [naam] contact|kanaal|beide|nergens'");
      return true;
    }

    if (b == NULL) {
      if (v == 0xFF || v == IPM_DST_GLOBAAL) {
        snprintf(reply, reply_max, "Err - globaal moet contact, kanaal of beide zijn");
        return true;
      }
      _dst = v;
      ipmTouch();
      dstTekst(IPM_DST_GLOBAAL, dt, sizeof(dt));
      snprintf(reply, reply_max, "OK - via %s (werkelijk: %s)", woord, dt);
      return true;
    }
    int i = monVind(a);
    if (i < 0) { snprintf(reply, reply_max, "Err - geen monitor '%s'", a); return true; }
    /* "nergens" per monitor is een geldige keuze: een apparaat dat je wel wil
     * zien in 'ipmon' maar waarvoor niemand gewekt hoeft te worden. Dat kan
     * niet met de drie vlaggen, dus het krijgt een eigen waarde. */
    _mon[i].dst = (v == 0xFF) ? (uint8_t)IPM_DST_NERGENS : v;
    ipmTouch();
    dstTekst(_mon[i].dst, dt, sizeof(dt));
    snprintf(reply, reply_max, "OK - %s via %s (werkelijk: %s)", _mon[i].naam, woord, dt);
    return true;
  }

  // ------------------------------------------------------------- proef
  /* Een testmelding langs de ingestelde wegen. Zonder dit moet je een apparaat
   * uitzetten om te zien of de melding ergens aankomt, en dat is precies het
   * soort test dat niemand doet. Zelfde gedachte als 'openhop melding test'. */
  if (strcmp(w, "proef") == 0) {
    char tekst[IPM_ALERT_TEXT_MAX];
    snprintf(tekst, sizeof(tekst), "ipmon proefmelding van deze repeater");
    int n = alarmBezorg(IPM_DST_GLOBAAL, "proef", "-", false, tekst);
    char dt[20];
    dstTekst(IPM_DST_GLOBAAL, dt, sizeof(dt));
    if (n == 0) {
      snprintf(reply, reply_max, "Err - nergens heen (%s); zie 'ipmon contact' en 'ipmon kanaal'", dt);
    } else {
      snprintf(reply, reply_max, "OK - proef verstuurd langs %d weg(en): %s", n, dt);
    }
    return true;
  }

  // -------------------------------------------------------------- add
  if (strcmp(w, "add") == 0) {
    char* naam = nextWord(&cursor);
    char* host = nextWord(&cursor);
    char* soort = nextWord(&cursor);
    char* iv = nextWord(&cursor);
    if (naam == NULL || host == NULL) {
      snprintf(reply, reply_max, "ipmon add <naam> <host> [ping|snmp] [interval-s]");
      return true;
    }
    if (_count >= IPM_MAX) { snprintf(reply, reply_max, "Err - vol (%d monitors)", IPM_MAX); return true; }
    if (strlen(naam) >= IPM_NAME_MAX || !veiligeTekst(naam, false)) {
      snprintf(reply, reply_max, "Err - naam: letters, cijfers, - en _, max %d", IPM_NAME_MAX - 1);
      return true;
    }
    if (strlen(host) >= IPM_HOST_MAX || !veiligeTekst(host, true)) {
      snprintf(reply, reply_max, "Err - host: IP of hostnaam, max %d tekens", IPM_HOST_MAX - 1);
      return true;
    }
    if (monVind(naam) >= 0) { snprintf(reply, reply_max, "Err - '%s' bestaat al", naam); return true; }

    IpmEntry m;
    monDefaults(m);
    strcpy(m.naam, naam);
    strcpy(m.host, host);
    if (soort != NULL) {
      if (strcmp(soort, "snmp") == 0) m.soort = IPM_SNMP;
      else if (strcmp(soort, "ping") == 0) m.soort = IPM_PING;
      else { snprintf(reply, reply_max, "Err - soort is 'ping' of 'snmp'"); return true; }
    }
    if (iv != NULL) {
      long v = atol(iv);
      if (v < IPM_IV_MIN || v > IPM_IV_MAX) {
        snprintf(reply, reply_max, "Err - interval %d..%d seconden", IPM_IV_MIN, IPM_IV_MAX);
        return true;
      }
      m.interval = (uint16_t)v;
    }
    m.volgende = millis() + 1000UL;
    _mon[_count++] = m;
    ipmTouch();
    snprintf(reply, reply_max, "OK - %d:%s %s %s elke %us%s", _count, m.naam, m.host,
             (m.soort == IPM_SNMP) ? "snmp" : "ping", (unsigned)m.interval,
             ipm_enabled() ? "" : " (ipmon staat nog uit)");
    return true;
  }

  // -------------------------------------------------------------- del
  if (strcmp(w, "del") == 0 || strcmp(w, "rm") == 0) {
    char* a = nextWord(&cursor);
    int i = monVind(a);
    if (i < 0) { snprintf(reply, reply_max, "Err - 'ipmon del <naam|nr>'"); return true; }
    char naam[IPM_NAME_MAX];
    strcpy(naam, _mon[i].naam);
    if (_cur == i) probeAfbreken();
    for (int j = i; j + 1 < _count; j++) _mon[j] = _mon[j + 1];
    _count--;
    _cur = -1;
    _laatste = 0;
    ipmTouch();
    snprintf(reply, reply_max, "OK - %s weg, %d over", naam, _count);
    return true;
  }

  // ------------------------------------------------------------- test
  /* Niet wachten op het antwoord: deze CLI moet binnen één pakket terug zijn,
   * en een ping die anderhalve seconde blokkeert is anderhalve seconde waarin
   * de node geen pakketten doorgeeft. De meting wordt vooraan de rij gezet; de
   * uitslag staat een paar seconden later in 'ipmon <naam>'. */
  if (strcmp(w, "test") == 0) {
    char* a = nextWord(&cursor);
    int i = monVind(a);
    if (i < 0) { snprintf(reply, reply_max, "Err - 'ipmon test <naam|nr>'"); return true; }
    _mon[i].volgende = millis();
    _mon[i].ip = 0;                  // ook de naam opnieuw opzoeken
    _laatste = (i + _count - 1) % _count;
    snprintf(reply, reply_max, "OK - %s wordt nu gemeten, kijk zo met 'ipmon %s'",
             _mon[i].naam, _mon[i].naam);
    return true;
  }

  // ------------------------------------------------------------- snmp
  if (strcmp(w, "snmp") == 0) {
    char* a = nextWord(&cursor);
    char* comm = nextWord(&cursor);
    char* oid = nextWord(&cursor);
    char* ver = nextWord(&cursor);
    int i = monVind(a);
    if (i < 0) {
      snprintf(reply, reply_max, "ipmon snmp <naam|nr> <community> [oid] [v1|v2c]");
      return true;
    }
    IpmEntry &m = _mon[i];
    if (comm == NULL) {
      snprintf(reply, reply_max, "%s: %s %s %s", m.naam, m.comm, m.oid,
               (m.snmp_ver == 1) ? "v1" : "v2c");
      return true;
    }
    if (strlen(comm) >= IPM_COMM_MAX || !veiligeTekst(comm, true)) {
      snprintf(reply, reply_max, "Err - community: letters, cijfers, - _ . :, max %d", IPM_COMM_MAX - 1);
      return true;
    }
    if (oid != NULL) {
      uint8_t probe[IPM_OID_MAX];
      if (strlen(oid) >= IPM_OID_MAX || !veiligeTekst(oid, true) ||
          oidEncode(oid, probe, sizeof(probe)) <= 0) {
        snprintf(reply, reply_max, "Err - OID in puntnotatie, bv. 1.3.6.1.2.1.1.3.0");
        return true;
      }
      strcpy(m.oid, oid);
    }
    if (ver != NULL) {
      if (strcmp(ver, "v1") == 0) m.snmp_ver = 1;
      else if (strcmp(ver, "v2c") == 0) m.snmp_ver = 2;
      else { snprintf(reply, reply_max, "Err - versie is 'v1' of 'v2c'"); return true; }
    }
    strcpy(m.comm, comm);
    m.soort = IPM_SNMP;
    ipmTouch();
    snprintf(reply, reply_max, "OK - %s snmp %s %s %s", m.naam, m.comm, m.oid,
             (m.snmp_ver == 1) ? "v1" : "v2c");
    return true;
  }

  // --------------------------------------------------------- interval
  if (strcmp(w, "interval") == 0 || strcmp(w, "iv") == 0) {
    char* a = nextWord(&cursor);
    char* b = nextWord(&cursor);
    int i = monVind(a);
    if (i < 0 || b == NULL) { snprintf(reply, reply_max, "Err - 'ipmon interval <naam|nr> <sec>'"); return true; }
    long v = atol(b);
    if (v < IPM_IV_MIN || v > IPM_IV_MAX) {
      snprintf(reply, reply_max, "Err - interval %d..%d seconden", IPM_IV_MIN, IPM_IV_MAX);
      return true;
    }
    _mon[i].interval = (uint16_t)v;
    ipmTouch();
    snprintf(reply, reply_max, "OK - %s elke %lus", _mon[i].naam, v);
    return true;
  }

  // ------------------------------------------------------------ fails
  if (strcmp(w, "fails") == 0 || strcmp(w, "drempel") == 0) {
    char* a = nextWord(&cursor);
    if (a == NULL) { snprintf(reply, reply_max, "drempel %u mislukkingen op rij", (unsigned)_drempel); return true; }
    long v = atol(a);
    if (v < 1 || v > IPM_FAILS_MAX) { snprintf(reply, reply_max, "Err - drempel 1..%d", IPM_FAILS_MAX); return true; }
    _drempel = (uint8_t)v;
    ipmTouch();
    snprintf(reply, reply_max, "OK - alarm na %ld mislukkingen op rij", v);
    return true;
  }

  // ------------------------------------------------------------ reset
  if (strcmp(w, "reset") == 0) {
    probeAfbreken();
    _count = 0;
    _enabled = false;
    _disarmed = false;
    _drempel = IPM_FAILS_DEFAULT;
    _alarmen = 0;
    ipmTouch();
    snprintf(reply, reply_max, "OK - alle monitors weg en ipmon UIT");
    return true;
  }

  // ------------------------------------- 'ipmon <naam>': één monitor tonen
  {
    int i = monVind(w);
    if (i >= 0) {
      IpmEntry &m = _mon[i];
      unsigned long geleden = m.ooit_ok ? (millis() - m.laatste_ok) / 1000UL : 0;
      int p = snprintf(reply, reply_max, "%d %s %s %s %s iv=%us fout=%u ok=%lu/%lu",
                       i + 1, m.naam, m.host, (m.soort == IPM_SNMP) ? "snmp" : "ping",
                       uitslagTekst(m), (unsigned)m.interval, (unsigned)m.fouten,
                       (unsigned long)m.n_ok, (unsigned long)(m.n_ok + m.n_fout));
      if (m.ooit_ok && (size_t)p < reply_max) {
        p += snprintf(reply + p, reply_max - p, " laatst=%lus rtt=%ums", geleden, (unsigned)m.rtt);
      }
      if (m.waarde[0] && (size_t)p < reply_max) {
        snprintf(reply + p, reply_max - p, " [%s]", m.waarde);
      }
      return true;
    }
  }

  snprintf(reply, reply_max,
           "Err - ipmon [list|add|del|on|off|test|snmp|interval|fails|"
           "contact|kanaal|via|proef|reset]");
  return true;
}

// ------------------------------------------- toegangshaken voor WifiAuto

bool ipm_info(int i, IpmInfo* uit) {
  if (uit == nullptr || i < 0 || i >= _count) return false;
  const IpmEntry &m = _mon[i];
  strncpy(uit->naam, m.naam, sizeof(uit->naam) - 1);
  uit->naam[sizeof(uit->naam) - 1] = 0;
  uit->aan = m.aan;
  uit->bezig = (_state != IPS_IDLE && _cur == i);
  uit->uitslag = m.uitslag;
  uit->fouten = m.fouten;
  uit->interval = m.interval;
  uit->metingen = m.n_ok + m.n_fout;
  return true;
}

int ipm_find_name(const char* naam) {
  if (naam == nullptr || *naam == 0) return -1;
  for (int i = 0; i < _count; i++) {
    if (strcasecmp(_mon[i].naam, naam) == 0) return i;
  }
  return -1;
}

void ipm_measure_now(int i) {
  if (!_begonnen || i < 0 || i >= _count) return;
  if (!ipm_enabled() || !_net_ok) return;
  if (_state != IPS_IDLE && _cur == i) return;       // loopt al
  _mon[i].volgende = millis();
  _laatste = (i + _count - 1) % _count;               // zelfde kunstgreep als 'ipmon test'
}

bool ipm_alert_pending() {
  if (!_begonnen || !ipm_enabled() || !_net_ok) return false;
  if (millis() - _net_sinds < IPM_SETTLE_MS) return false;
  for (int i = 0; i < _count; i++) {
    if (_mon[i].alarm_pending || _mon[i].herstel_pending) return true;
  }
  return false;
}

// -------------------------------------------------- bewerkscherm (GET /api/ipmon)

size_t ipm_edit_json(char* out, size_t max, IpmEscFn esc) {
  if (out == nullptr || esc == nullptr || max < 200) return 0;
  size_t p = ipm_summary_json(out, max, false);
  if (p < 2 || out[p - 1] != '}') return 0;
  p--;                                           // de sluitaccolade eraf; we gaan verder in hetzelfde object
  int n = snprintf(out + p, max - p, ",\"max\":%d,\"disarmed\":%d,\"mon\":[", IPM_MAX, _disarmed ? 1 : 0);
  if (n < 0 || (size_t)n >= max - p) return 0;
  p += (size_t)n;

  bool afgekapt = false;
  char en[IPM_NAME_MAX * 2 + 4], eh[IPM_HOST_MAX * 2 + 4], ev[IPM_VALUE_MAX * 2 + 4], eo[IPM_OID_MAX * 2 + 4];
  const size_t staart = 24;                      // ruimte voor "],"trunc":1}" en de nul
  for (int i = 0; i < _count; i++) {
    const IpmEntry &m = _mon[i];
    esc(en, sizeof(en), m.naam);
    esc(eh, sizeof(eh), m.host);
    esc(ev, sizeof(ev), m.waarde);
    esc(eo, sizeof(eo), m.soort == IPM_SNMP ? m.oid : "");
    unsigned long geleden = m.ooit_ok ? (millis() - m.laatste_ok) / 1000UL : 0;
    int r = snprintf(out + p, max - p,
      "%s{\"i\":%d,\"n\":\"%s\",\"h\":\"%s\",\"k\":%u,\"en\":%u,\"st\":%u,\"f\":%u,\"rtt\":%u,"
      "\"iv\":%u,\"ok\":%lu,\"bad\":%lu,\"ago\":%lu,\"val\":\"%s\",\"d\":%u,\"cs\":%u,"
      "\"oid\":\"%s\",\"sv\":%u}",
      i ? "," : "", i + 1, en, eh, (unsigned)m.soort, m.aan ? 1u : 0u, (unsigned)m.uitslag,
      (unsigned)m.fouten, (unsigned)m.rtt, (unsigned)m.interval, (unsigned long)m.n_ok,
      (unsigned long)m.n_fout, geleden, ev, (unsigned)m.dst,
      (m.soort == IPM_SNMP && m.comm[0]) ? 1u : 0u, eo, (unsigned)(m.snmp_ver == 1 ? 1 : 2));
    if (r < 0 || (size_t)r + staart >= max - p) { afgekapt = true; break; }
    p += (size_t)r;
  }
  n = snprintf(out + p, max - p, "],\"trunc\":%d}", afgekapt ? 1 : 0);
  if (n < 0 || (size_t)n >= max - p) return 0;
  return p + (size_t)n;
}

bool ipm_command_web(const char* rest, char* reply, size_t reply_max) {
  const char* a = rest ? rest : "";
  while (*a == ' ') a++;
  if (strncmp(a, "proef", 5) == 0 && (a[5] == 0 || a[5] == ' ')) {
    _proef_web = true;
    snprintf(reply, reply_max, "OK - proefmelding staat klaar en vertrekt zo; kijk in de meldingenlijst of ze aankwam");
    return true;
  }
  return ipm_command(rest, reply, reply_max);
}

// -------------------------------------------------- DNS-plekken voor andere modules

#define IPM_DNS_PLEKKEN 3
enum { DSL_VRIJ = 0, DSL_LOOPT = 1, DSL_KLAAR = 2, DSL_VERLATEN = 3 };

struct IpmDnsPlek {
  char naam[IPM_HOST_MAX];
  volatile uint32_t ip;
  volatile uint32_t verlaten_ms;                 // wanneer de eigenaar het opgaf (voor het terugnemen hieronder)
  volatile uint8_t staat;
};
static IpmDnsPlek _dsl[IPM_DNS_PLEKKEN];

/* lwip roept de callback ALTIJD aan, ook bij een time-out (met een lege uitslag). Mocht
 * dat ooit niet gebeuren, dan blijft een verlaten plek anders voor altijd bezet; na een
 * minuut -- ruim langer dan lwip zelf wacht -- nemen we hem dus terug. */
#define IPM_DNS_VERLATEN_MS 60000UL

/* Door de callback of door dslStart() aangeroepen, in de tcpip-thread. Is de
 * eigenaar al vertrokken (verlaten), dan geeft DEZE aanroep de plek vrij. */
static void dslKlaar(IpmDnsPlek* p, uint32_t ip) {
  p->ip = ip;
  uint8_t verwacht = DSL_LOOPT;
  if (!__atomic_compare_exchange_n(&p->staat, &verwacht, (uint8_t)DSL_KLAAR, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&p->staat, (uint8_t)DSL_VRIJ, __ATOMIC_RELEASE);
  }
}

static void dslGevonden(const char* naam, const ip_addr_t* adres, void* arg) {
  (void)naam;
  dslKlaar((IpmDnsPlek*)arg, (adres != nullptr && IP_IS_V4(adres)) ? ip4_addr_get_u32(ip_2_ip4(adres)) : 0);
}

static void dslStart(void* arg) {                  // draait IN de tcpip-thread
  IpmDnsPlek* p = (IpmDnsPlek*)arg;
  ip_addr_t adres;
  err_t e = dns_gethostbyname(p->naam, &adres, dslGevonden, p);
  if (e == ERR_OK) dslKlaar(p, IP_IS_V4(&adres) ? ip4_addr_get_u32(ip_2_ip4(&adres)) : 0);
  else if (e != ERR_INPROGRESS) dslKlaar(p, 0);
}

int ipm_dns_start(const char* naam) {
  if (naam == nullptr || *naam == 0 || strlen(naam) >= IPM_HOST_MAX) return -1;
  for (int i = 0; i < IPM_DNS_PLEKKEN; i++) {
    uint8_t st = __atomic_load_n(&_dsl[i].staat, __ATOMIC_ACQUIRE);
    if (st == DSL_VERLATEN && (uint32_t)(millis() - _dsl[i].verlaten_ms) > IPM_DNS_VERLATEN_MS) {
      uint8_t verwacht = DSL_VERLATEN;                    // terugnemen, tenzij de callback ons net voor is
      if (__atomic_compare_exchange_n(&_dsl[i].staat, &verwacht, (uint8_t)DSL_VRIJ, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) st = DSL_VRIJ;
    }
    if (st != DSL_VRIJ) continue;
    strncpy(_dsl[i].naam, naam, sizeof(_dsl[i].naam) - 1);
    _dsl[i].naam[sizeof(_dsl[i].naam) - 1] = 0;
    _dsl[i].ip = 0;
    __atomic_store_n(&_dsl[i].staat, (uint8_t)DSL_LOOPT, __ATOMIC_RELEASE);
    if (tcpip_try_callback(dslStart, &_dsl[i]) != ERR_OK) {
      __atomic_store_n(&_dsl[i].staat, (uint8_t)DSL_VRIJ, __ATOMIC_RELEASE);
      return -1;
    }
    return i;
  }
  return -1;
}

int ipm_dns_poll(int plek, uint32_t* ip) {
  if (plek < 0 || plek >= IPM_DNS_PLEKKEN) return -1;
  uint8_t s = __atomic_load_n(&_dsl[plek].staat, __ATOMIC_ACQUIRE);
  if (s == DSL_LOOPT) return 0;
  if (s != DSL_KLAAR) return -1;
  if (ip) *ip = _dsl[plek].ip;
  __atomic_store_n(&_dsl[plek].staat, (uint8_t)DSL_VRIJ, __ATOMIC_RELEASE);
  return 1;
}

void ipm_dns_cancel(int plek) {
  if (plek < 0 || plek >= IPM_DNS_PLEKKEN) return;
  uint8_t verwacht = DSL_LOOPT;
  _dsl[plek].verlaten_ms = (uint32_t)millis();
  if (!__atomic_compare_exchange_n(&_dsl[plek].staat, &verwacht, (uint8_t)DSL_VERLATEN, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    if (verwacht == DSL_KLAAR) __atomic_store_n(&_dsl[plek].staat, (uint8_t)DSL_VRIJ, __ATOMIC_RELEASE);   // al klaar: gewoon vrijgeven
  }
}
