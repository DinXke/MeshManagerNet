#include "FwUpdate.h"
#include "MeshManagerNet.h"   /* alleen voor MESHMANAGER_VERSION */
#include "BrownOut.h"

#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdarg.h>

#if defined(ESP32)
  #include <WiFi.h>
  #include <WiFiClientSecure.h>
  #include <HTTPClient.h>
  #include <Update.h>
  #include <esp_ota_ops.h>
  #include <mbedtls/sha256.h>

/* De volledige Mozilla-CA-bundel die in de ESP32-core meegeleverd wordt. Het
 * symbool komt uit libmbedtls.a (x509_crt_bundle.S) en de bundel belandt pas
 * in het beeld doordat we hem hier noemen -- ~64 kB flash, 0 byte RAM in rust.
 * De afweging tegen één vastgepinde root staat in FwUpdate.h. */
extern const uint8_t rootca_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
#endif

#ifndef MESHMANAGER_ENV
  #define MESHMANAGER_ENV ""
#endif

#define FWU_FILE      "/fwupd.cfg"
#define FWU_NOTE_FILE "/msfw.json"     /* hetzelfde bestand dat MeshManagerNet leest */
#define FWU_STACK     10240
#define FWU_UA        "MeshCore-Repeater-FwUpdate/1"

/* Hoe lang er gewacht mag worden op een verbinding en op bytes. Ruim: dit
 * loopt in een eigen taak en houdt niets op. Te krap is hier erger dan te
 * ruim -- een afgebroken download is een download die helemaal opnieuw moet. */
#define FWU_CONNECT_MS  15000
#define FWU_READ_MS     20000

/* Mislukte controle: niet meteen opnieuw hameren op GitHub. */
#define FWU_RETRY_MS    (15UL * 60UL * 1000UL)

/* Noodrem op een taak die niet terugkomt. Elke netwerkoproep hierin heeft zijn
 * eigen time-out, dus dit hoort onbereikbaar te zijn -- maar fwu_busy() houdt
 * de brownout-slaap tegen, en een vlag die eeuwig blijft staan zet een
 * zonnenode zijn beste bescherming uit. Na deze tijd melden we de taak als
 * vastgelopen en geven we die rem los; een tweede taak starten we nooit, want
 * wij weten niet of de eerste nog in Update zit te schrijven. */
#define FWU_JOB_MAX_MS  (40UL * 60UL * 1000UL)

static const char FWU_HEX[] = "0123456789abcdef";

// ===========================================================================
//  toestand
// ===========================================================================

static fs::FS*  _fs      = nullptr;
static bool     _armed   = true;

/* Instellingen (bewaard). */
static bool     _aan     = true;
static uint16_t _interval_h = FWU_DEF_INTERVAL;
static char     _repo[FWU_REPO_MAX] = FWU_DEF_REPO;
static char     _hand_sha[FWU_SHA_HEX + 1] = "";   /* met de hand opgegeven */

/* Wat de laatste controle opleverde (bewaard, zodat een herstart de melding
 * niet kwijt is). */
static FwuUitslag _uitslag = FWU_ONBEKEND;
static char     _ver[FWU_VER_MAX]     = "";
static char     _asset[FWU_ASSET_MAX] = "";
static char     _url[FWU_URL_MAX]     = "";
static uint32_t _grootte = 0;
static char     _digest[FWU_SHA_HEX + 1] = "";

/* Vluchtige toestand. */
static volatile FwuFase _fase = FWU_RUST;
static void*    _taak = nullptr;
static unsigned long _taak_start = 0;
static bool     _taak_vast = false;          // taak kwam niet terug
static volatile bool _taak_klaar   = false;
static volatile bool _wil_controle = false;
static volatile bool _wil_install  = false;
static volatile bool _install_ok   = false;
static char     _fout[FWU_MSG_MAX] = "";
static uint32_t _checks = 0, _check_fouten = 0;
static volatile uint32_t _gelezen = 0;
static uint32_t _totaal = 0;
static unsigned long _volgende_check = 0;
static unsigned long _laatste_check  = 0;    /* millis, 0 = nooit gekeken */
static bool     _dirty = false;
static unsigned long _save_due = 0;
static unsigned long _eigen_reboot_at = 0;

// ===========================================================================
//  kleine hulpjes
// ===========================================================================

static void fwuFout(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(_fout, sizeof(_fout), fmt, ap);
  va_end(ap);
  Serial.printf("FwUpdate: %s\n", _fout);
}

static void fwuMarkeer() {
  _dirty = true;
  if (_save_due == 0) _save_due = millis() + 2000;
}

static bool fwuIsHex64(const char* s) {
  if (s == nullptr) return false;
  int n = 0;
  for (; s[n]; n++) {
    if (n >= FWU_SHA_HEX) return false;
    if (!isxdigit((unsigned char)s[n])) return false;
  }
  return n == FWU_SHA_HEX;
}

/* SEMANTISCHE vergelijking, geen stringvergelijking. "2.9.0" is ouder dan
 * "2.16.0" en strcmp zegt precies het omgekeerde -- dat is de hele reden dat
 * deze functie bestaat.
 *
 * Een 'v' ervoor mag weg (releases heten doorgaans v2.17.0). Een achtervoegsel
 * ("-rc1", "+bouw3") telt als OUDER dan dezelfde versie zonder: een
 * release-kandidaat is de release niet. Ontbrekende delen zijn 0, dus "2.17"
 * is gelijk aan "2.17.0".
 *
 * fwuVergelijk() geeft -2 als een van beide niet te lezen is, en die waarde
 * wordt NERGENS als "ouder" of "nieuwer" gelezen. Een leeg of onzinnig
 * antwoord mag nooit als versie 0 gelden: dan zou elke node zichzelf eeuwig
 * als verouderd zien ten opzichte van niets. */
static bool fwuLeesVer(const char* s, int out[3], bool* suffix) {
  if (s == nullptr) return false;
  while (*s == ' ' || *s == 'v' || *s == 'V') s++;
  if (!isdigit((unsigned char)*s)) return false;
  out[0] = out[1] = out[2] = 0;
  *suffix = false;
  int i = 0;
  char* eind = nullptr;
  while (i < 3) {
    if (!isdigit((unsigned char)*s)) break;
    long v = strtol(s, &eind, 10);
    s = eind;
    if (v < 0) v = 0;
    if (v > 99999) v = 99999;
    out[i++] = (int)v;
    if (*s != '.') break;
    s++;
  }
  while (*s == ' ') s++;
  if (*s != 0) *suffix = true;         // alles na de cijfers is achtervoegsel
  return true;
}

static int fwuVergelijk(const char* a, const char* b) {
  int va[3], vb[3];
  bool sa = false, sb = false;
  if (!fwuLeesVer(a, va, &sa)) return -2;
  if (!fwuLeesVer(b, vb, &sb)) return -2;
  for (int i = 0; i < 3; i++) {
    if (va[i] != vb[i]) return va[i] > vb[i] ? 1 : -1;
  }
  if (sa == sb) return 0;
  return sa ? -1 : 1;                  // met achtervoegsel = ouder
}

// ===========================================================================
//  instellingen bewaren
// ===========================================================================

/* Platte regels, geen struct en geen echte JSON-parser. Zelfde afweging als
 * pfSave(): een regel die de parser niet meer begrijpt is één geweigerde
 * regel met de rest intact, en met een seriële kabel is te lezen wat de node
 * denkt dat hem verteld is. Een struct herinterpreteert bij een veld erbij
 * stilletjes alles wat erin staat, en de node die de schade toont hangt op
 * een dak. */
static void fwuSave() {
  if (_fs == nullptr) return;
  if (!brn_allow_write("fw-controle")) return;      // de poort, altijd
  File f = _fs->open(FWU_FILE, "w");
  if (!f) return;
  f.printf("# MeshManager firmwarecontrole -- regels zoals 'fwcheck <regel>'\n");
  f.printf("repo %s\n", _repo);
  f.printf("interval %u\n", (unsigned)_interval_h);
  if (_hand_sha[0]) f.printf("sha %s\n", _hand_sha);
  /* De gevonden release, zodat een herstart de melding niet wist. De UITSLAG
   * staat er met opzet niet bij: die wordt bij het laden afgeleid uit de
   * versie, want een bewaarde uitslag kan het oneens zijn met de firmware die
   * na een geslaagde upgrade draait -- en dan blijft de node melden dat er
   * een update klaarligt die hij net geïnstalleerd heeft. */
  if (_ver[0]) {
    f.printf("gevonden %s\n", _ver);
    if (_asset[0])  f.printf("asset %s\n", _asset);
    if (_url[0])    f.printf("url %s\n", _url);
    if (_grootte)   f.printf("grootte %lu\n", (unsigned long)_grootte);
    if (_digest[0]) f.printf("digest %s\n", _digest);
  }
  /* Als laatste, om dezelfde reden als bij het pakketfilter: alles hierboven
   * is onschadelijk zolang de controle uitstaat, dus een bestand dat
   * halverwege afbreekt laat een node achter die NIET uit zichzelf gaat
   * kijken, in plaats van een node met een halve configuratie die dat wel
   * doet. */
  if (_aan) f.printf("on\n");
  f.close();
}

static void fwuRegel(char* r) {
  while (*r == ' ') r++;
  if (*r == '#' || *r == 0) return;
  char* sp = strchr(r, ' ');
  const char* arg = "";
  if (sp) { *sp = 0; arg = sp + 1; while (*arg == ' ') arg++; }

  if (strcmp(r, "on") == 0)            _aan = true;
  else if (strcmp(r, "repo") == 0)     strncpy(_repo, arg, FWU_REPO_MAX - 1);
  else if (strcmp(r, "interval") == 0) _interval_h = (uint16_t)atoi(arg);
  else if (strcmp(r, "sha") == 0)      strncpy(_hand_sha, arg, FWU_SHA_HEX);
  else if (strcmp(r, "gevonden") == 0) strncpy(_ver, arg, FWU_VER_MAX - 1);
  else if (strcmp(r, "asset") == 0)    strncpy(_asset, arg, FWU_ASSET_MAX - 1);
  else if (strcmp(r, "url") == 0)      strncpy(_url, arg, FWU_URL_MAX - 1);
  else if (strcmp(r, "grootte") == 0)  _grootte = (uint32_t)strtoul(arg, nullptr, 10);
  else if (strcmp(r, "digest") == 0)   strncpy(_digest, arg, FWU_SHA_HEX);
}

static void fwuLoad() {
  if (_fs == nullptr || !_fs->exists(FWU_FILE)) return;
  File f = _fs->open(FWU_FILE, "r");
  if (!f) return;
  _aan = false;                       // 'on' moet in het bestand staan
  char regel[FWU_URL_MAX + 32];
  size_t n = 0;
  while (f.available()) {
    int c = f.read();
    if (c < 0) break;
    if (c == '\n' || c == '\r') {
      regel[n] = 0;
      if (n) fwuRegel(regel);
      n = 0;
      continue;
    }
    if (n < sizeof(regel) - 1) regel[n++] = (char)c;
  }
  regel[n] = 0;
  if (n) fwuRegel(regel);
  f.close();
}

static void fwuHerleidUitslag() {
  if (!_ver[0]) { _uitslag = FWU_ONBEKEND; return; }
  int c = fwuVergelijk(_ver, MESHMANAGER_VERSION);
  if (c == -2) { _uitslag = FWU_ONBEKEND; return; }
  _uitslag = (c > 0) ? FWU_NIEUWER : FWU_BIJ;
}

// ===========================================================================
//  het antwoord van de GitHub-API, stromend ontleed
// ===========================================================================

/* WAAROM ER GEEN JSON-BIBLIOTHEEK STAAT. Het antwoord van /releases/latest is
 * doorgaans een paar kilobyte, maar het veld "body" (de release-tekst) heeft
 * geen bovengrens en kan er in zijn eentje tientallen kB van zijn. Dat in één
 * String zetten is op dit bord een heap-piek bovenop een TLS-verbinding die
 * al tientallen kB vraagt, en de node die daarop omvalt hangt op een dak.
 *
 * Dit ontleedt dus STROMEND: byte erin, toestand bij, niets bewaard behalve de
 * handvol velden die we nodig hebben. Het is geen volledige JSON-parser -- het
 * telt accolades, haakjes en aanhalingstekens en herkent sleutel/waarde-paren
 * op de twee niveaus die ertoe doen. Een veld dat niet past wordt afgekapt EN
 * gemarkeerd, nooit stilletjes half gelezen: een halve URL die als hele URL
 * doorgaat, is precies het soort fout dat hier niet mag. */

struct FwuAsset {
  char name[FWU_ASSET_MAX];
  char url[FWU_URL_MAX];
  char digest[FWU_SHA_HEX + 1];
  uint32_t size;
};

static struct {
  int   obj, arr;
  bool  in_str, esc;
  bool  heeft_wacht;
  int   assets_arr;                 // arr-niveau van de assets-array, 0 = niet
  bool  volgende_arr_assets;
  char  tok[FWU_URL_MAX + 8];
  int   tok_n;
  bool  tok_kort;
  char  wacht[FWU_URL_MAX + 8];
  bool  wacht_kort;
  char  sleutel[40];
  char  lit[24];
  int   lit_n;
  // oogst
  char  tag[FWU_VER_MAX];
  char  api_msg[48];
  FwuAsset cur;
  FwuAsset bin;                     // beste .bin voor deze env
  FwuAsset sha;                     // bijbehorend .sha256-bestand
  bool  bin_exact;
} _sc;

static void fwuScanInit() { memset(&_sc, 0, sizeof(_sc)); }

/* Eén afgeronde asset beoordelen. Twee plaatsen en geen tabel: we hebben maar
 * twee dingen nodig (het beeld en zijn sha256-bestand), allebei te herkennen
 * aan hun NAAM, dus een lijst van alle assets bijhouden om er later doorheen
 * te lopen zou alleen geheugen kosten. */
static void fwuAssetKlaar() {
  const char* env = MESHMANAGER_ENV;
  if (!_sc.cur.name[0] || env[0] == 0) return;
  if (strstr(_sc.cur.name, env) == nullptr) return;   // niet voor dit bord

  size_t n = strlen(_sc.cur.name);
  if (n > 7 && strcmp(_sc.cur.name + n - 7, ".sha256") == 0) {
    if (!_sc.sha.name[0]) _sc.sha = _sc.cur;
    return;
  }
  if (n > 4 && strcmp(_sc.cur.name + n - 4, ".bin") == 0) {
    /* Precies "<env>.bin" wint van "<env>-2.17.0.bin": wie beide publiceert,
     * bedoelt de eerste als het standaardbeeld. */
    char exact[FWU_ASSET_MAX];
    snprintf(exact, sizeof(exact), "%s.bin", env);
    bool is_exact = (strcmp(_sc.cur.name, exact) == 0);
    if (!_sc.bin.name[0] || (is_exact && !_sc.bin_exact)) {
      _sc.bin = _sc.cur;
      _sc.bin_exact = is_exact;
    }
  }
}

static void fwuWaarde(const char* w, bool kort) {
  if (_sc.obj == 1 && _sc.assets_arr == 0) {
    if (strcmp(_sc.sleutel, "tag_name") == 0 && !kort) {
      strncpy(_sc.tag, w, FWU_VER_MAX - 1);
    } else if (strcmp(_sc.sleutel, "message") == 0) {
      strncpy(_sc.api_msg, w, sizeof(_sc.api_msg) - 1);
    }
    return;
  }
  if (_sc.assets_arr > 0 && _sc.obj == 2) {
    if (strcmp(_sc.sleutel, "name") == 0 && !kort) {
      strncpy(_sc.cur.name, w, FWU_ASSET_MAX - 1);
    } else if (strcmp(_sc.sleutel, "browser_download_url") == 0 && !kort) {
      strncpy(_sc.cur.url, w, FWU_URL_MAX - 1);
    } else if (strcmp(_sc.sleutel, "size") == 0) {
      _sc.cur.size = (uint32_t)strtoul(w, nullptr, 10);
    } else if (strcmp(_sc.sleutel, "digest") == 0) {
      /* GitHub geeft "sha256:<hex>". Een ander algoritme negeren we gewoon:
       * we controleren wat we kunnen controleren en doen niet alsof. */
      if (strncmp(w, "sha256:", 7) == 0 && fwuIsHex64(w + 7)) {
        strncpy(_sc.cur.digest, w + 7, FWU_SHA_HEX);
      }
    }
  }
}

static void fwuLitKlaar() {
  if (_sc.lit_n == 0) return;
  _sc.lit[_sc.lit_n] = 0;
  _sc.lit_n = 0;
  fwuWaarde(_sc.lit, false);
}

/* De wachtende string blijkt een waarde te zijn: er kwam geen ':' achter. */
static void fwuWachtAlsWaarde() {
  if (!_sc.heeft_wacht) return;
  _sc.heeft_wacht = false;
  fwuWaarde(_sc.wacht, _sc.wacht_kort);
}

static void fwuScanFeed(const uint8_t* d, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char c = (char)d[i];

    if (_sc.in_str) {
      if (_sc.esc) {
        _sc.esc = false;
        /* Alleen de ontsnappingen die in een naam of URL kunnen staan. Een
         * \uXXXX komt er als losse tekens in; dat kan een naam lelijk maken
         * maar nooit een verkeerde match opleveren, want we vergelijken op
         * vaste ASCII-achtervoegsels. */
        char u = c;
        if (c == 'n') u = '\n'; else if (c == 't') u = '\t';
        else if (c == 'r') u = '\r'; else if (c == 'b') u = '\b';
        if (_sc.tok_n < (int)sizeof(_sc.tok) - 1) _sc.tok[_sc.tok_n++] = u;
        else _sc.tok_kort = true;
        continue;
      }
      if (c == '\\') { _sc.esc = true; continue; }
      if (c == '"') {
        _sc.in_str = false;
        _sc.tok[_sc.tok_n] = 0;
        fwuWachtAlsWaarde();         // twee strings na elkaar: array-element
        memcpy(_sc.wacht, _sc.tok, (size_t)_sc.tok_n + 1);
        _sc.wacht_kort  = _sc.tok_kort;
        _sc.heeft_wacht = true;
        continue;
      }
      if (_sc.tok_n < (int)sizeof(_sc.tok) - 1) _sc.tok[_sc.tok_n++] = c;
      else _sc.tok_kort = true;
      continue;
    }

    if (c == '"') {
      fwuLitKlaar();
      _sc.in_str = true; _sc.tok_n = 0; _sc.tok_kort = false;
      continue;
    }
    if (c == ':') {
      if (_sc.heeft_wacht) {         // de wachtende string was een SLEUTEL
        _sc.heeft_wacht = false;
        strncpy(_sc.sleutel, _sc.wacht, sizeof(_sc.sleutel) - 1);
        _sc.sleutel[sizeof(_sc.sleutel) - 1] = 0;
        if (_sc.obj == 1 && strcmp(_sc.sleutel, "assets") == 0) {
          _sc.volgende_arr_assets = true;
        }
      }
      continue;
    }
    if (c == ',') {
      fwuLitKlaar(); fwuWachtAlsWaarde();
      _sc.sleutel[0] = 0;
      continue;
    }
    if (c == '{') {
      fwuLitKlaar(); fwuWachtAlsWaarde();
      _sc.obj++;
      if (_sc.assets_arr > 0 && _sc.obj == 2) memset(&_sc.cur, 0, sizeof(_sc.cur));
      _sc.sleutel[0] = 0;
      continue;
    }
    if (c == '}') {
      fwuLitKlaar(); fwuWachtAlsWaarde();
      if (_sc.assets_arr > 0 && _sc.obj == 2) fwuAssetKlaar();
      if (_sc.obj > 0) _sc.obj--;
      _sc.sleutel[0] = 0;
      continue;
    }
    if (c == '[') {
      fwuLitKlaar(); fwuWachtAlsWaarde();
      _sc.arr++;
      if (_sc.volgende_arr_assets) { _sc.assets_arr = _sc.arr; _sc.volgende_arr_assets = false; }
      continue;
    }
    if (c == ']') {
      fwuLitKlaar(); fwuWachtAlsWaarde();
      if (_sc.assets_arr == _sc.arr) _sc.assets_arr = 0;
      if (_sc.arr > 0) _sc.arr--;
      _sc.sleutel[0] = 0;
      continue;
    }
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') { fwuLitKlaar(); continue; }

    if (_sc.lit_n < (int)sizeof(_sc.lit) - 1) _sc.lit[_sc.lit_n++] = c;
  }
}

#if defined(ESP32)

// ===========================================================================
//  sha256 over wat er werkelijk geschreven wordt
// ===========================================================================

static mbedtls_sha256_context _sha_ctx;

/* mbedtls hernoemde deze in 3.0: het achtervoegsel _ret bestond alleen zolang
 * er retourwaarden werden toegevoegd. Core 2.x levert mbedtls 2.x, core 3.x
 * levert 3.x -- zelfde keuze op compileertijd als in MeshManagerNet.cpp. */
#if defined(MBEDTLS_VERSION_MAJOR) && MBEDTLS_VERSION_MAJOR >= 3
  #define FWU_SHA_STARTS(c)       mbedtls_sha256_starts((c), 0)
  #define FWU_SHA_UPDATE(c, d, n) mbedtls_sha256_update((c), (d), (n))
  #define FWU_SHA_FINISH(c, o)    mbedtls_sha256_finish((c), (o))
#else
  #define FWU_SHA_STARTS(c)       mbedtls_sha256_starts_ret((c), 0)
  #define FWU_SHA_UPDATE(c, d, n) mbedtls_sha256_update_ret((c), (d), (n))
  #define FWU_SHA_FINISH(c, o)    mbedtls_sha256_finish_ret((c), (o))
#endif

// ===========================================================================
//  twee putjes voor HTTPClient::writeToStream()
// ===========================================================================

/* WAAROM writeToStream() EN NIET getStreamPtr(). Een antwoord van GitHub mag
 * chunked zijn, en dan staan er lengtevelden tussen de inhoud. Wie zelf uit
 * de socket leest, schrijft die lengtevelden mee in de firmware. HTTPClient
 * kent dat raamwerk al; wij zeggen alleen waar de bytes heen moeten. */

class FwuJsonPut : public Stream {
public:
  size_t write(uint8_t b) { return write(&b, 1); }
  size_t write(const uint8_t* d, size_t n) { fwuScanFeed(d, n); return n; }
  int available() { return 0; }
  int read() { return -1; }
  int peek() { return -1; }
  void flush() {}
};

/* Het beeld: sha256 bijhouden EN naar de passieve partitie schrijven, in één
 * doorgang. Precies de volgorde van fwBody() in MeshManagerNet.cpp --
 * schrijven mag, want de partitie waar we UIT draaien blijft ongemoeid;
 * definitief wordt het pas bij Update.end(true), en daar komen we alleen als
 * de digest klopt. */
class FwuFlashPut : public Stream {
public:
  bool fout = false;
  char reden[48];
  FwuFlashPut() { reden[0] = 0; }
  size_t write(uint8_t b) { return write(&b, 1); }
  size_t write(const uint8_t* d, size_t n) {
    if (fout) return 0;
    FWU_SHA_UPDATE(&_sha_ctx, d, n);
    if (Update.write(const_cast<uint8_t*>(d), n) != n) {
      fout = true;
      snprintf(reden, sizeof(reden), "%s", Update.errorString());
      return 0;
    }
    _gelezen += (uint32_t)n;
    /* Even ademhalen. Een flashschrijfactie legt de instructiecache telkens
     * kort stil; zonder deze yield krijgt niets anders op dit bord lucht. */
    vTaskDelay(1);
    return n;
  }
  int available() { return 0; }
  int read() { return -1; }
  int peek() { return -1; }
  void flush() {}
};

// ===========================================================================
//  HTTPS
// ===========================================================================

/* ÉÉN plek waar een verbinding wordt opgezet, zodat er ook maar één plek is
 * waar de certificaatcontrole staat. setInsecure() komt in dit bestand niet
 * voor en hoort er nooit in te komen: wie op het netwerk een eigen antwoord
 * kan geven, levert anders een eigen BEELD aan een node die dat uitvoert.
 *
 * setReuse(false) is hier geen netheid maar noodzaak. HTTPClient houdt een
 * verbinding standaard open om te hergebruiken, en bij het volgen van een
 * doorverwijzing naar een ANDER domein (api.github.com ->
 * objects.githubusercontent.com) is dat precies verkeerd: het nieuwe verzoek
 * zou dan over de oude TLS-sessie gaan, met de verkeerde Host en zonder dat
 * het certificaat van het nieuwe domein ooit bekeken is. De core vangt dat
 * tegenwoordig zelf af in beginInternal(), maar een veiligheidseigenschap die
 * afhangt van een volgorde diep in andermans bibliotheek, zetten we hier zelf
 * vast. */
static bool fwuOpen(HTTPClient& http, WiFiClientSecure& tls, const char* url,
                    bool json, int* code) {
  tls.setCACertBundle(rootca_crt_bundle_start);
  tls.setHandshakeTimeout(FWU_READ_MS / 1000);
  tls.setTimeout(FWU_READ_MS / 1000);

  if (!http.begin(tls, String(url))) {
    fwuFout("URL niet te lezen");
    return false;
  }
  http.setReuse(false);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setRedirectLimit(5);
  http.setConnectTimeout(FWU_CONNECT_MS);
  http.setTimeout(FWU_READ_MS);
  http.addHeader("User-Agent", FWU_UA);
  if (json) {
    http.addHeader("Accept", "application/vnd.github+json");
    http.addHeader("X-GitHub-Api-Version", "2022-11-28");
  }

  int c = http.GET();
  *code = c;
  if (c < 0) {
    fwuFout("verbinden mislukt: %s", HTTPClient::errorToString(c).c_str());
    return false;
  }
  return true;
}

/* Het sha256-bestand naast het beeld. Alleen nodig als de asset zelf geen
 * 'digest' heeft -- dat veld geeft GitHub sinds 2024, maar oudere releases
 * hebben het niet en een publicatiescript dat een .sha256 neerzet is nog
 * steeds gebruikelijk.
 *
 * Dit gebeurt tijdens de CONTROLE en niet tijdens het installeren, zodat de
 * digest bij de rest van de vondst in /fwupd.cfg belandt. Anders zou een
 * herstart tussen "gevonden" en "install" hem kwijt zijn, en dan weigert de
 * installatie op een node die wel degelijk alles had. */
static bool fwuHaalSidecar(char* hex, size_t hex_max) {
  if (!_sc.sha.url[0]) return false;
  WiFiClientSecure tls;
  HTTPClient http;
  int code = 0;
  if (!fwuOpen(http, tls, _sc.sha.url, false, &code)) { http.end(); return false; }
  int len = http.getSize();
  if (code != 200 || len > 256) { http.end(); return false; }
  String s = http.getString();          // hooguit een paar tientallen bytes
  http.end();
  s.trim();
  if (s.length() < FWU_SHA_HEX) return false;
  for (int i = 0; i < FWU_SHA_HEX; i++) hex[i] = (char)tolower((unsigned char)s[i]);
  hex[FWU_SHA_HEX] = 0;
  (void)hex_max;
  return fwuIsHex64(hex);
}

// ===========================================================================
//  de controle
// ===========================================================================

static void fwuDoeControle() {
  _checks++;
  _fout[0] = 0;

  char url[FWU_REPO_MAX + 64];
  snprintf(url, sizeof(url), "https://api.github.com/repos/%s/releases/latest", _repo);

  WiFiClientSecure tls;
  HTTPClient http;
  int code = 0;
  if (!fwuOpen(http, tls, url, true, &code)) {
    http.end();
    _check_fouten++;
    _uitslag = FWU_FOUT;
    return;
  }

  /* 404 is hier GEEN fout maar een ANTWOORD: deze repo heeft (nog) geen
   * enkele release. Dat is vandaag de werkelijke toestand van de repo waar dit
   * naar kijkt, en het verdient een eigen uitslag. Een lege versie die als 0
   * gelezen zou worden, merkt elke node eeuwig als verouderd aan. */
  if (code == 404) {
    http.end();
    _uitslag = FWU_GEEN_RELEASE;
    _laatste_check = millis();
    snprintf(_fout, sizeof(_fout), "geen release in %s", _repo);
    Serial.printf("FwUpdate: %s\n", _fout);
    return;
  }
  if (code == 403 || code == 429) {
    http.end();
    _check_fouten++;
    _uitslag = FWU_FOUT;
    fwuFout("GitHub weigert (%d): te veel bevragingen, interval verhogen", code);
    return;
  }
  if (code != 200) {
    http.end();
    _check_fouten++;
    _uitslag = FWU_FOUT;
    fwuFout("GitHub antwoordde %d", code);
    return;
  }

  fwuScanInit();
  FwuJsonPut put;
  int gelezen = http.writeToStream(&put);
  http.end();

  if (gelezen < 0) {
    _check_fouten++;
    _uitslag = FWU_FOUT;
    fwuFout("antwoord afgebroken: %s", HTTPClient::errorToString(gelezen).c_str());
    return;
  }

  _laatste_check = millis();

  if (!_sc.tag[0]) {
    _check_fouten++;
    _uitslag = _sc.api_msg[0] ? FWU_GEEN_RELEASE : FWU_FOUT;
    fwuFout("geen tag_name in het antwoord%s%.32s",
            _sc.api_msg[0] ? ": " : "", _sc.api_msg);
    return;
  }

  int c = fwuVergelijk(_sc.tag, MESHMANAGER_VERSION);
  if (c == -2) {
    _check_fouten++;
    _uitslag = FWU_ONBEKEND;
    fwuFout("versie '%.16s' niet te lezen", _sc.tag);
    return;
  }

  /* Een sha256-bestand erbij halen als de asset er zelf geen heeft -- nu, niet
   * straks bij het installeren. Zie fwuHaalSidecar(). */
  if (_sc.bin.url[0] && !_sc.bin.digest[0]) {
    char hex[FWU_SHA_HEX + 1];
    if (fwuHaalSidecar(hex, sizeof(hex))) strcpy(_sc.bin.digest, hex);
  }

  /* Pas hier overschrijven we wat we hadden: een mislukte controle mag een
   * eerdere vondst niet wissen. */
  strncpy(_ver, _sc.tag, FWU_VER_MAX - 1);           _ver[FWU_VER_MAX - 1] = 0;
  strncpy(_asset, _sc.bin.name, FWU_ASSET_MAX - 1);  _asset[FWU_ASSET_MAX - 1] = 0;
  strncpy(_url, _sc.bin.url, FWU_URL_MAX - 1);       _url[FWU_URL_MAX - 1] = 0;
  _grootte = _sc.bin.size;
  strncpy(_digest, _sc.bin.digest, FWU_SHA_HEX);     _digest[FWU_SHA_HEX] = 0;

  _uitslag = (c > 0) ? FWU_NIEUWER : FWU_BIJ;
  fwuMarkeer();

  /* Er is een nieuwere release, maar geen beeld voor DIT bord. Melden en niet
   * verzwijgen: anders staat er een node te wachten op een knop die het nooit
   * gaat doen. */
  if (c > 0 && !_url[0]) {
    snprintf(_fout, sizeof(_fout), "%s heeft geen beeld voor env '%s'",
             _ver, MESHMANAGER_ENV[0] ? MESHMANAGER_ENV : "(niet gezet)");
  }
  Serial.printf("FwUpdate: hier v%s, daar %s -> %s\n",
                MESHMANAGER_VERSION, _ver,
                c > 0 ? "nieuwer" : (c == 0 ? "gelijk" : "ouder"));
}

// ===========================================================================
//  de installatie
// ===========================================================================

static void fwuDoeInstall() {
  _fout[0] = 0;
  _install_ok = false;
  _gelezen = 0;
  _totaal  = 0;

  /* De digest moet VOORAF bekend zijn. TLS zegt met wie we praten; het zegt
   * niet dat de bytes heel in de flash beland zijn, en Update.end(true) zet de
   * bootpartitie om. Zonder iets om tegen te vergelijken is dat een sprong in
   * het duister op een node die vier meter hoog hangt. */
  char want[FWU_SHA_HEX + 1] = "";
  if (_hand_sha[0])    strcpy(want, _hand_sha);
  else if (_digest[0]) strcpy(want, _digest);
  else {
    fwuFout("geen sha256 bij deze release ('fwcheck sha <hex>' om hem op te geven)");
    return;
  }

  WiFiClientSecure tls;
  HTTPClient http;
  int code = 0;
  if (!fwuOpen(http, tls, _url, false, &code)) { http.end(); return; }
  if (code != 200) {
    http.end();
    fwuFout("beeld ophalen gaf %d", code);
    return;
  }

  int len = http.getSize();
  if (len <= 0) {
    http.end();
    fwuFout("geen Content-Length; zonder lengte beginnen we er niet aan");
    return;
  }
  _totaal = (uint32_t)len;

  /* Tweede mening over de lengte, net als de 'size'-parameter bij /api/fw.
   * Het vangt niets wat de digest niet ook vangt, maar het vangt het VOORDAT
   * de partitie gewist is -- en het verschil tussen "geweigerd" en "gewist en
   * daarna geweigerd" telt op een node waar je niet bij kan. */
  if (_grootte && _grootte != _totaal) {
    http.end();
    fwuFout("lengte %lu wijkt af van de %lu uit de API",
            (unsigned long)_totaal, (unsigned long)_grootte);
    return;
  }

  /* Weigeren in plaats van meedoen: twee schrijvers op één Update-object
   * vlechten hun bytes door elkaar in één partitie. */
  if (Update.isRunning()) {
    http.end();
    fwuFout("er loopt al een firmware-upload");
    return;
  }

  /* De echte lengte, niet UPDATE_SIZE_UNKNOWN: die wist de hele sleuf van
   * 6,4 MB vooraf. Update weigert hier ook meteen een beeld dat niet past en
   * controleert het ESP32-magic op het eerste blok, dus een foutpagina die als
   * .bin bewaard is strandt hier met een leesbare reden in plaats van veel
   * later bij de digest. */
  if (!Update.begin((size_t)_totaal, U_FLASH)) {
    http.end();
    fwuFout("begin: %s", Update.errorString());
    return;
  }

  mbedtls_sha256_init(&_sha_ctx);
  FWU_SHA_STARTS(&_sha_ctx);
  Serial.printf("FwUpdate: %s ophalen, %lu bytes\n", _asset, (unsigned long)_totaal);

  FwuFlashPut put;
  int geschreven = http.writeToStream(&put);
  http.end();

  if (put.fout) {
    Update.abort();
    mbedtls_sha256_free(&_sha_ctx);
    fwuFout("schrijven: %s na %lu bytes", put.reden, (unsigned long)_gelezen);
    return;
  }
  if (geschreven < 0 || (uint32_t)geschreven != _totaal) {
    Update.abort();
    mbedtls_sha256_free(&_sha_ctx);
    fwuFout("kort: %lu van %lu bytes", (unsigned long)_gelezen, (unsigned long)_totaal);
    return;
  }

  uint8_t dig[32];
  FWU_SHA_FINISH(&_sha_ctx, dig);
  mbedtls_sha256_free(&_sha_ctx);
  char have[FWU_SHA_HEX + 1];
  for (int i = 0; i < 32; i++) {
    have[i * 2]     = FWU_HEX[dig[i] >> 4];
    have[i * 2 + 1] = FWU_HEX[dig[i] & 0x0f];
  }
  have[FWU_SHA_HEX] = 0;

  if (strcmp(have, want) != 0) {
    Update.abort();
    fwuFout("sha256 klopt niet; niets omgezet, deze node draait gewoon door");
    return;
  }

  /* DE ENIGE DEFINITIEVE HANDELING, en pas nu. */
  if (!Update.end(true)) {
    fwuFout("end: %s", Update.errorString());
    return;
  }

  _install_ok = true;
  Serial.printf("FwUpdate: %s geschreven en geverifieerd\n", _ver);
}

// ===========================================================================
//  de achtergrondtaak
// ===========================================================================

/* Al het netwerkwerk staat hier, en alleen hier. Een TLS-handdruk is op dit
 * bord seconden werk en is met mbedtls niet in hapjes op te delen zoals
 * IpMonitor dat met ICMP en SNMP wel doet; de mesh-lus mag daar nooit op
 * wachten. Twee dingen gebeuren met opzet NIET hier: herstarten en naar flash
 * schrijven van de instellingen. Allebei horen in fwu_loop(). */
static void fwuTaak(void*) {
  if (_wil_install) {
    _wil_install = false;
    fwuDoeInstall();
  } else {
    _wil_controle = false;
    fwuDoeControle();
  }
  _taak_klaar = true;
  vTaskDelete(nullptr);
}

#endif  // ESP32

// ===========================================================================
//  haken naar MeshManagerNet (zwak; zie FwUpdate.h)
// ===========================================================================

__attribute__((weak)) void fwu_host_note_other(const char* ver, const char* slot) {
  if (_fs == nullptr) return;
  if (!brn_allow_write("fw-notitie")) return;
  File f = _fs->open(FWU_NOTE_FILE, "w");
  if (!f) return;
  f.printf("{\"ver\":\"%.23s\",\"slot\":\"%.15s\"}", ver, slot);
  f.close();
}

__attribute__((weak)) void fwu_host_schedule_reboot(uint32_t ms) {
  _eigen_reboot_at = millis() + ms;
  if (_eigen_reboot_at == 0) _eigen_reboot_at = 1;
}

// ===========================================================================
//  begin / loop
// ===========================================================================

void fwu_begin(fs::FS& fs, bool armed) {
  _fs = &fs;
  _armed = armed;
  fwuLoad();
  fwuHerleidUitslag();
  /* Niet meteen kijken. Vlak na een herstart komt wifi op, adverteert de mesh
   * en wordt de accu gemeten; een TLS-handdruk is daar de slechtste extra
   * belasting bovenop. */
  _volgende_check = millis() + FWU_BOOT_DELAY_MS;
  Serial.printf("FwUpdate: v%s, env=%s, repo=%s, controle %s (%u u)\n",
                MESHMANAGER_VERSION,
                MESHMANAGER_ENV[0] ? MESHMANAGER_ENV : "(niet gezet)",
                _repo, (_aan && _armed) ? "aan" : "uit", (unsigned)_interval_h);
}

void fwu_loop() {
#if defined(ESP32)
  if (_fs == nullptr) return;

  /* Terugval voor het geval MeshManagerNet de herstart-haak niet overgenomen
   * heeft. Vooraan, zodat hij ook werkt als alles hieronder terugkeert. */
  if (_eigen_reboot_at != 0 && (long)(millis() - _eigen_reboot_at) >= 0) {
    Serial.flush();
    ESP.restart();
  }

  // Lui wegschrijven: nooit vanuit de taak, nooit vaker dan nodig.
  if (_dirty && _save_due != 0 && (long)(millis() - _save_due) >= 0) {
    _dirty = false; _save_due = 0;
    fwuSave();
  }

  // Taak klaar: afhandelen in de hoofdlus, waar herstarten veilig is.
  if (_taak_klaar) {
    _taak_klaar = false;
    _taak = nullptr;
    _taak_vast = false;
    if (_fase == FWU_OPHALEN && _install_ok) {
      _fase = FWU_GEREED;
      /* Wij draaien nu nog het OUDE beeld; na de herstart is dat het beeld dat
       * achterblijft in de sleuf waar we dan niet uit draaien. Dit is wat
       * 'wifi fw rollback' straks een versienummer geeft in plaats van
       * "onbekende versie" -- en dat commando is het vangnet voor een beeld
       * dat wel opstart maar het netwerk kwijt is. */
      const esp_partition_t* run = esp_ota_get_running_partition();
      fwu_host_note_other(MESHMANAGER_VERSION, run ? run->label : "?");
      /* Drie seconden, net als 'wifi fw rollback': een antwoord over de mesh
       * moet nog versleuteld worden, in de rij staan en de lucht in voordat
       * deze node mag verdwijnen. */
      Serial.println("FwUpdate: herstart over 3 s");
      fwu_host_schedule_reboot(3000);
      /* Vangnet. Een beeld dat geschreven en geverifieerd is maar waar nooit
       * naartoe geboot wordt, is het ergste van twee werelden: de sleuf is
       * gevuld, de bootpartitie staat om, en deze node blijft op het oude
       * beeld draaien tot iemand hem met de hand herstart. Neemt
       * MeshManagerNet de haak over, dan herstart die al na 3 s en komen we
       * hier nooit. */
      if (_eigen_reboot_at == 0) _eigen_reboot_at = millis() + 10000;
    } else {
      _fase = FWU_RUST;
    }
    return;
  }
  if (_taak != nullptr) {                // loopt nog
    if (!_taak_vast && (long)(millis() - _taak_start) > (long)FWU_JOB_MAX_MS) {
      _taak_vast = true;                 // rem los; zie FWU_JOB_MAX_MS
      fwuFout("achtergrondtaak kwam niet terug na %lu min",
              (unsigned long)(FWU_JOB_MAX_MS / 60000UL));
    }
    return;
  }
  if (_fase == FWU_GEREED) return;       // wachten op de herstart

  // Periodieke controle inplannen.
  if (_aan && _armed && _interval_h > 0 && !_wil_controle && !_wil_install &&
      (long)(millis() - _volgende_check) >= 0) {
    _wil_controle = true;
  }

  if (!_wil_controle && !_wil_install) { _fase = FWU_RUST; return; }

  /* Vanaf hier willen we het netwerk op. Alles wat niet kan, strandt HIER en
   * niet in de taak: een taak opstarten om meteen vast te stellen dat er geen
   * wifi is, kost 10 kB stack voor niets. */
  if (WiFi.status() != WL_CONNECTED) {
    if (_wil_controle) {
      /* Geen fout en geen uitslag: zonder netwerk weten we het gewoon niet.
       * Straks opnieuw. */
      _volgende_check = millis() + FWU_RETRY_MS;
      _wil_controle = false;
    } else {
      _wil_install = false;
      fwuFout("geen wifi");
    }
    _fase = FWU_RUST;
    return;
  }
  if (ESP.getFreeHeap() < FWU_MIN_HEAP) {
    if (_wil_controle) {
      _volgende_check = millis() + FWU_RETRY_MS;
      _wil_controle = false;
    } else {
      _wil_install = false;
      fwuFout("te weinig geheugen (%lu vrij, %u nodig)",
              (unsigned long)ESP.getFreeHeap(), (unsigned)FWU_MIN_HEAP);
    }
    _fase = FWU_RUST;
    return;
  }

  bool install = _wil_install;
  _fase = install ? FWU_OPHALEN : FWU_CONTROLE;
  if (!install) _volgende_check = millis() + (unsigned long)_interval_h * 3600UL * 1000UL;

  TaskHandle_t h = nullptr;
  if (xTaskCreate(fwuTaak, "fwupd", FWU_STACK, nullptr, 1, &h) != pdPASS) {
    _taak = nullptr;
    _wil_controle = false; _wil_install = false;
    _fase = FWU_RUST;
    fwuFout("kon de achtergrondtaak niet starten");
    return;
  }
  _taak = (void*)h;
  _taak_start = millis();
  _taak_vast = false;
#endif
}

bool fwu_busy() { return _fase != FWU_RUST && !_taak_vast; }

// ===========================================================================
//  uitlezen
// ===========================================================================

bool        fwu_enabled()        { return _aan && _armed; }
FwuFase     fwu_fase()           { return _fase; }
FwuUitslag  fwu_uitslag()        { return _uitslag; }
const char* fwu_latest_version() { return _ver; }
const char* fwu_last_error()     { return _fout; }
uint16_t    fwu_interval_h()     { return _interval_h; }

bool fwu_update_available() { return _uitslag == FWU_NIEUWER && _url[0] != 0; }

static const char* fwuUitslagTekst() {
  switch (_uitslag) {
    case FWU_BIJ:          return "bij";
    case FWU_NIEUWER:      return "nieuwer beschikbaar";
    case FWU_GEEN_RELEASE: return "geen release";
    case FWU_FOUT:         return "fout";
    default:               return "onbekend";
  }
}

void fwu_status_nl(char* uit, size_t max) {
  if (max == 0) return;
  if (_fase == FWU_OPHALEN) {
    snprintf(uit, max, "fw: %s ophalen, %lu/%lu kB%s", _ver,
             (unsigned long)(_gelezen / 1024), (unsigned long)(_totaal / 1024),
             _taak_vast ? " -- VAST" : "");
    return;
  }
  if (_fase == FWU_CONTROLE) {
    snprintf(uit, max, "fw: controle loopt%s", _taak_vast ? " -- VAST" : "");
    return;
  }
  if (_fase == FWU_GEREED) {
    snprintf(uit, max, "fw: %s geschreven, herstart volgt", _ver);
    return;
  }

  char wanneer[28];
  if (_laatste_check == 0) snprintf(wanneer, sizeof(wanneer), "nooit gekeken");
  else snprintf(wanneer, sizeof(wanneer), "%lu min geleden",
                (unsigned long)((millis() - _laatste_check) / 60000UL));

  if (_uitslag == FWU_NIEUWER) {
    snprintf(uit, max, "fw: hier v%s, GitHub %s -- %s (%s)",
             MESHMANAGER_VERSION, _ver,
             _url[0] ? "'fwcheck install ja'" : "geen beeld voor deze env", wanneer);
    return;
  }
  snprintf(uit, max, "fw: v%s, %s, controle %s (%u u), %s",
           MESHMANAGER_VERSION, fwuUitslagTekst(),
           (_aan && _armed) ? "aan" : "uit", (unsigned)_interval_h, wanneer);
}

int fwu_fill_json(char* uit, size_t max) {
  int n = snprintf(uit, max,
    "\"fw_uitslag\":\"%s\",\"fw_nieuw\":%d,\"fw_ver\":\"%s\",\"fw_fase\":%d",
    fwuUitslagTekst(), fwu_update_available() ? 1 : 0, _ver, (int)_fase);
  /* Afgekapt is erger dan niets: de aanroeper telt deze waarde bij zijn
   * schrijfpositie op en zou daarmee buiten zijn eigen buffer komen. */
  if (n < 0 || (size_t)n >= max) { if (max) uit[0] = 0; return 0; }
  return n;
}

/* Een tekst voor in een JSON-veld, zonder iets dat de JSON kapot maakt.
 * Aanhalingstekens, backslashes en stuurtekens worden een underscore. Twee
 * velden komen van buiten: de tag van een GitHub-release en een foutregel die
 * een serverantwoord kan bevatten. Dat is geen invoer die we vertrouwen. */
static const char* fwuSchoon(char* uit, size_t max, const char* in) {
  size_t n = 0;
  for (; in && *in && n + 1 < max; in++) {
    unsigned char c = (unsigned char)*in;
    uit[n++] = (c == '"' || c == '\\' || c < 0x20) ? '_' : (char)c;
  }
  uit[n] = 0;
  return uit;
}

size_t fwu_json(char* uit, size_t max) {
  char s_repo[FWU_REPO_MAX], s_ver[FWU_VER_MAX], s_asset[FWU_ASSET_MAX];
  char s_sha[FWU_SHA_HEX + 1], s_fout[FWU_MSG_MAX];
  int n = snprintf(uit, max,
    "{\"aan\":%d,\"armed\":%d,\"interval\":%u,\"repo\":\"%s\",\"env\":\"%s\","
    "\"hier\":\"%s\",\"daar\":\"%s\",\"uitslag\":\"%s\",\"nieuw\":%d,"
    "\"asset\":\"%s\",\"grootte\":%lu,\"sha\":\"%s\",\"shabron\":\"%s\","
    "\"fase\":%d,\"vast\":%d,\"gelezen\":%lu,\"totaal\":%lu,"
    "\"checks\":%lu,\"fouten\":%lu,\"laatste_min\":%ld,\"fout\":\"%s\"}",
    _aan ? 1 : 0, _armed ? 1 : 0, (unsigned)_interval_h, fwuSchoon(s_repo, sizeof(s_repo), _repo),
    MESHMANAGER_ENV[0] ? MESHMANAGER_ENV : "",
    MESHMANAGER_VERSION, fwuSchoon(s_ver, sizeof(s_ver), _ver), fwuUitslagTekst(), fwu_update_available() ? 1 : 0,
    fwuSchoon(s_asset, sizeof(s_asset), _asset), (unsigned long)_grootte,
    fwuSchoon(s_sha, sizeof(s_sha), _hand_sha[0] ? _hand_sha : _digest),
    _hand_sha[0] ? "hand" : (_digest[0] ? "api" : "geen"),
    (int)_fase, _taak_vast ? 1 : 0, (unsigned long)_gelezen, (unsigned long)_totaal,
    (unsigned long)_checks, (unsigned long)_check_fouten,
    _laatste_check == 0 ? -1L : (long)((millis() - _laatste_check) / 60000UL),
    fwuSchoon(s_fout, sizeof(s_fout), _fout));
  if (n < 0 || (size_t)n >= max) return 0;
  return (size_t)n;
}

// ===========================================================================
//  de CLI
// ===========================================================================

/* Eén parser voor de seriële CLI, de telnetconsole, de beheerpagina en de DM's
 * over de mesh. Niets blokkeert hier: werk wordt in de rij gezet en het
 * antwoord vertrekt meteen. Bij een DM wacht de mesh op dat antwoord, en een
 * antwoord dat op een TLS-handdruk staat te wachten is een antwoord dat nooit
 * komt. */
bool fwu_command(const char* rest, char* reply, size_t reply_max) {
  if (rest == nullptr || reply == nullptr || reply_max == 0) return false;
  const char* a = rest;
  while (*a == ' ') a++;

  if (*a == 0) { fwu_status_nl(reply, reply_max); return true; }

  if (strcmp(a, "nu") == 0) {
    if (_fase != FWU_RUST) { snprintf(reply, reply_max, "Err - er loopt al iets"); return true; }
    _wil_controle = true;
    _volgende_check = millis();
    snprintf(reply, reply_max, "OK - controle gestart; uitslag zo in 'fwcheck'");
    return true;
  }

  if (strcmp(a, "on") == 0 || strcmp(a, "aan") == 0) {
    _aan = true; fwuMarkeer();
    snprintf(reply, reply_max, "OK - periodieke controle aan (%u u)", (unsigned)_interval_h);
    return true;
  }
  if (strcmp(a, "uit") == 0 || strcmp(a, "off") == 0) {
    _aan = false; fwuMarkeer();
    snprintf(reply, reply_max, "OK - periodieke controle uit");
    return true;
  }

  if (strncmp(a, "interval", 8) == 0 && (a[8] == 0 || a[8] == ' ')) {
    const char* v = a + 8;
    while (*v == ' ') v++;
    if (*v == 0) {
      snprintf(reply, reply_max, "fwcheck interval %u u (0 = alleen op verzoek)",
               (unsigned)_interval_h);
      return true;
    }
    long u = strtol(v, nullptr, 10);
    if (u < 0 || u > 24 * 30) { snprintf(reply, reply_max, "Err - interval 0..720 uur"); return true; }
    _interval_h = (uint16_t)u;
    _volgende_check = millis() + (unsigned long)_interval_h * 3600UL * 1000UL;
    fwuMarkeer();
    snprintf(reply, reply_max, "OK - interval %u u%s", (unsigned)_interval_h,
             _interval_h == 0 ? " (alleen op verzoek)" : "");
    return true;
  }

  if (strncmp(a, "repo", 4) == 0 && (a[4] == 0 || a[4] == ' ')) {
    const char* v = a + 4;
    while (*v == ' ') v++;
    if (*v == 0) { snprintf(reply, reply_max, "fwcheck repo %s", _repo); return true; }
    if (strchr(v, '/') == nullptr || strlen(v) >= FWU_REPO_MAX) {
      snprintf(reply, reply_max, "Err - verwacht eigenaar/naam (max %d tekens)", FWU_REPO_MAX - 1);
      return true;
    }
    strncpy(_repo, v, FWU_REPO_MAX - 1); _repo[FWU_REPO_MAX - 1] = 0;
    // Een andere repo maakt de vorige vondst betekenisloos.
    _ver[0] = _asset[0] = _url[0] = _digest[0] = 0;
    _grootte = 0; _uitslag = FWU_ONBEKEND;
    fwuMarkeer();
    snprintf(reply, reply_max, "OK - repo %s; 'fwcheck nu' om te kijken", _repo);
    return true;
  }

  if (strncmp(a, "sha", 3) == 0 && (a[3] == 0 || a[3] == ' ')) {
    const char* v = a + 3;
    while (*v == ' ') v++;
    if (*v == 0) {
      snprintf(reply, reply_max, "sha: %s (%s)",
               _hand_sha[0] ? _hand_sha : (_digest[0] ? _digest : "geen"),
               _hand_sha[0] ? "hand" : (_digest[0] ? "api" : "-"));
      return true;
    }
    if (strcmp(v, "uit") == 0) {
      _hand_sha[0] = 0; fwuMarkeer();
      snprintf(reply, reply_max, "OK - handmatige sha gewist");
      return true;
    }
    if (!fwuIsHex64(v)) { snprintf(reply, reply_max, "Err - sha256 is 64 hextekens"); return true; }
    for (int i = 0; i < FWU_SHA_HEX; i++) _hand_sha[i] = (char)tolower((unsigned char)v[i]);
    _hand_sha[FWU_SHA_HEX] = 0;
    fwuMarkeer();
    snprintf(reply, reply_max, "OK - sha256 opgegeven");
    return true;
  }

  if (strcmp(a, "vergeet") == 0) {
    _ver[0] = _asset[0] = _url[0] = _digest[0] = 0;
    _grootte = 0; _uitslag = FWU_ONBEKEND; _fout[0] = 0;
    fwuMarkeer();
    snprintf(reply, reply_max, "OK - gevonden release gewist");
    return true;
  }

  if (strncmp(a, "install", 7) == 0 && (a[7] == 0 || a[7] == ' ')) {
    const char* v = a + 7;
    while (*v == ' ') v++;

    /* Alle weigeringen VOOR de bevestiging, zodat 'fwcheck install' zonder
     * 'ja' altijd eerlijk zegt of die knop iets zou doen. */
    if (_fase != FWU_RUST) { snprintf(reply, reply_max, "Err - er loopt al iets"); return true; }
    if (!fwu_update_available()) {
      snprintf(reply, reply_max, "Err - niets te installeren (%s)", fwuUitslagTekst());
      return true;
    }
    if (MESHMANAGER_ENV[0] == 0) {
      snprintf(reply, reply_max, "Err - MESHMANAGER_ENV niet gezet; geen beeld kan matchen");
      return true;
    }
    if (strstr(_asset, MESHMANAGER_ENV) == nullptr) {
      snprintf(reply, reply_max, "Err - '%s' is niet voor env %s", _asset, MESHMANAGER_ENV);
      return true;
    }
    /* Niet aan een OTA beginnen met een lege cel. De brownout-module weigert
     * de schrijfacties toch al; hier stranden is duidelijker dan halverwege. */
    if (brn_write_blocked()) {
      snprintf(reply, reply_max, "Err - accu %u%%: eerst laden, dan pas flashen",
               (unsigned)brn_pct());
      return true;
    }

    if (strcmp(v, "ja") != 0) {
      snprintf(reply, reply_max, "%s -> %s (%lu kB). Bevestig met 'fwcheck install ja'",
               MESHMANAGER_VERSION, _ver, (unsigned long)(_grootte / 1024));
      return true;
    }

    _wil_install = true;
    snprintf(reply, reply_max, "OK - %s wordt opgehaald; node herstart bij succes", _ver);
    return true;
  }

  snprintf(reply, reply_max,
           "fwcheck [nu|install [ja]|interval <u>|repo <e/n>|sha <hex>|vergeet|on|uit]");
  return true;
}
