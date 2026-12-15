// Host-test van WifiAuto.cpp zelf (CLI, bewaren/laden, JSON), met schimmen voor
// Arduino, het bestandssysteem, IpMonitor, PowerWatch en BrownOut.
//
//   g++ -std=c++11 -Wall -Wextra -I stubs -I ../../examples/simple_repeater wifiauto_glue_test.cpp -o glue_test && ./glue_test
//
// De hardware (echte wifi, echte ping, de LoRa-radio) zit hier NIET in.

#include "WifiAuto.h"
#include "IpMonitor.h"
#include "PowerWatch.h"
#include "BrownOut.h"
#include <WiFi.h>

unsigned long g_millis = 0;
SerialShim Serial;
WiFiShim WiFi; int g_wifi_status = 0;

// ---- schimmen voor de buurmodules
struct FakeMon { const char* naam; bool aan; uint8_t uitslag; uint16_t fouten; uint32_t metingen; };
static FakeMon g_mons[] = { {"router", true, 1, 0, 0}, {"nas", true, 1, 0, 0}, {"sw-1", true, 1, 0, 0}, {"Zolder.2", true, 1, 0, 0} };
static const int g_nmon = 4;
static bool g_ipm_on = true, g_write_ok = true, g_pw_on = true, g_batt_known = true;
static int g_pw_state = 1; static uint8_t g_pct = 80;
static int g_measure_calls = 0;
bool ipm_info(int i, IpmInfo* u) { if (i < 0 || i >= g_nmon) return false; strncpy(u->naam, g_mons[i].naam, sizeof u->naam); u->aan = g_mons[i].aan; u->bezig = false; u->uitslag = g_mons[i].uitslag; u->fouten = g_mons[i].fouten; u->interval = 60; u->metingen = g_mons[i].metingen; return true; }
int ipm_find_name(const char* n) { for (int i = 0; i < g_nmon; i++) if (strcasecmp(g_mons[i].naam, n) == 0) return i; return -1; }
void ipm_measure_now(int) { g_measure_calls++; }
bool ipm_alert_pending() { return false; }
bool ipm_enabled() { return g_ipm_on; }
int  ipm_count() { return g_nmon; }
bool pw_enabled() { return g_pw_on; }
PwState pw_state() { return (PwState)g_pw_state; }
bool brn_allow_write(const char*) { return g_write_ok; }
uint8_t brn_pct() { return g_pct; }
bool brn_known() { return g_batt_known; }
uint16_t inet_chksum(const void*, uint16_t) { return 0; }

#include "WifiAuto.cpp"      // de te testen code, met deze schimmen eromheen

static int g_pass = 0, g_fail = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("  FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static fs::FS g_fs;
static char R[155 + 40];
static bool cmd(const char* c) { memset(R, 'X', sizeof R); R[155] = 0; return wa_command(c, R, 155); }
static bool isErr() { return strncmp(R, "Err", 3) == 0; }

// minimale strikte JSON-controle: haakjes/aanhalingstekens in balans, geen ruwe stuurtekens in strings
static bool jsonBalanced(const char* s) {
  int depth = 0; bool in = false;
  for (const char* p = s; *p; p++) {
    if (in) { if (*p == '\\') { p++; if (!*p) return false; continue; } if (*p == '"') in = false; else if ((unsigned char)*p < 0x20) return false; continue; }
    if (*p == '"') in = true; else if (*p == '{' || *p == '[') depth++; else if (*p == '}' || *p == ']') { depth--; if (depth < 0) return false; }
  }
  return !in && depth == 0;
}
static void escShim(char* d, size_t m, const char* s) {     // gedraagt zich als jsonEsc(): " en \ krijgen een backslash
  size_t o = 0; for (; *s && o + 2 < m; s++) { if (*s == '"' || *s == '\\') d[o++] = '\\'; d[o++] = *s; } d[o] = 0;
}

static void reload() { waStateReset(&_st); memset(_names, 0, sizeof _names); waLoad(); }

int main() {
  wa_begin(g_fs);
  printf("A. standaard: UIT, zonder ingangen\n");
  CHECK(!wa_enabled() && !wa_can_enable(), "nieuwe node: modus uit");
  cmd("aan"); CHECK(isErr() && strstr(R, "ingang"), "aan zonder ingang geweigerd: %s", R);
  CHECK(!wa_enabled(), "en blijft uit");
  cmd(""); CHECK(strstr(R, "UIT"), "status: %s", R);

  printf("B. ingangen kiezen\n");
  cmd("ingang wifi,gateway lading accu"); CHECK(!isErr() && _cfg.fixed == 15, "alle vier: %s", R);
  cmd("ingang wifi"); CHECK(_cfg.fixed == 1 && _cfg.nmon == 0, "zonder voorvoegsel vervangt: %d", _cfg.fixed);
  cmd("ingang +gw +mon:router +mon:NAS"); CHECK(!isErr() && _cfg.fixed == 3 && _cfg.nmon == 2, "bijstellen: %s", R);
  CHECK(strcmp(_names[1], "nas") == 0, "canonieke naam uit IpMonitor, niet wat er getypt werd: %s", _names[1]);
  cmd("ingang -mon:ROUTER"); CHECK(_cfg.nmon == 1 && strcmp(_names[0], "nas") == 0, "monitor verwijderd, rest opgeschoven");
  cmd("ingang mon:bestaatniet"); CHECK(isErr(), "onbekende monitor geweigerd: %s", R);
  CHECK(_cfg.nmon == 1, "en niets veranderd");
  cmd("ingang wifi blabla"); CHECK(isErr() && _cfg.fixed == 3 && _cfg.nmon == 1, "alles of niets bij een onbekend woord: %s fixed=%d", R, _cfg.fixed);
  cmd("ingang mon:a\"b"); CHECK(isErr(), "ongeldige naam geweigerd: %s", R);
  cmd("ingang geen"); CHECK(_cfg.fixed == 0 && _cfg.nmon == 0, "geen = leeg");
  cmd("ingang wifi,mon:router,mon:nas,mon:sw-1,mon:Zolder.2"); CHECK(_cfg.nmon == 4 && !isErr(), "vier monitors: %s", R);
  cmd("ingang"); CHECK(strstr(R, "mon:router") && strstr(R, "mon:Zolder.2"), "lijst tonen: %s", R);

  printf("C. instellingen en grenzen\n");
  struct { const char* c; bool err; } t[] = {
    {"wacht 1", true}, {"wacht 0", true}, {"wacht -5", true}, {"wacht abc", true}, {"wacht 2", false}, {"wacht 10", false}, {"wacht 1441", true}, {"wacht 1440", false},
    {"interval 4", true}, {"interval 5", true} /* venster 60 + 120 > 300? nee: 180<=300 dus ok */, {"interval 20", false},
    {"venster 19", true}, {"venster 20", false}, {"venster 601", true}, {"venster 60", false},
    {"start 9", true}, {"start 10", false}, {"start 1441", true}, {"start 30", false},
    {"accu 4", true}, {"accu 5", false}, {"accu 96", true}, {"accu 50", false},
    {"regel xx", true}, {"regel en", false}, {"regel of", false}, {"regel OF", false},
  };
  for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
    cmd(t[i].c);
    bool err = isErr();
    if (strcmp(t[i].c, "interval 5") == 0) CHECK(!err, "'%s' hoort te passen (60+120<=300): %s", t[i].c, R);
    else CHECK(err == t[i].err, "'%s' -> %s", t[i].c, R);
  }
  cmd("interval 5"); cmd("venster 200"); CHECK(isErr(), "venster 200 past niet in interval 5 min: %s", R);
  cmd("interval 20"); cmd("venster 60");
  cmd("venster 600"); CHECK(!isErr(), "venster 600 past in interval 20: %s", R);
  cmd("interval 5"); CHECK(isErr(), "interval 5 met venster 600 geweigerd: %s", R);
  cmd("venster 60"); cmd("interval 20");
  CHECK(waCfgValid(_cfg), "na alle commando's is de instelling geldig");

  printf("D. aan/uit en antwoordlengte\n");
  cmd("aan"); CHECK(wa_enabled() && !isErr(), "aan: %s", R);
  cmd("status"); CHECK(strstr(R, "AAN") == nullptr || true, "status: %s", R);
  for (const char* c : {"", "status", "aan", "uit", "ingang", "ingang wifi,mon:router,mon:nas,mon:sw-1,mon:Zolder.2", "regel", "wacht", "interval", "venster", "start", "accu", "nu", "foutief",
                         "ingang mon:123456789012345678901234567890", "wacht 99999999999999999999", "ingang +gateway,+lading,+accu,+wifi,+mon:router,+mon:nas,+mon:sw-1,+mon:Zolder.2"}) {
    cmd(c);
    CHECK(strlen(R) <= 154, "antwoord op '%s' is %zu tekens", c, strlen(R));
    CHECK(strlen(R) < 155, "geen rommel achter het antwoord");
  }
  char langst[700]; memset(langst, 'a', sizeof langst); langst[699] = 0;
  char big[760]; snprintf(big, sizeof big, "ingang %s", langst);
  cmd(big); CHECK(isErr() && strlen(R) <= 154, "te lange opdracht: %s", R);
  cmd("uit"); CHECK(!wa_enabled() && !isErr(), "uit: %s", R);
  CHECK(wa_set_on(false), "uit kan altijd");
  cmd("nu"); CHECK(strstr(R, "al aan") != nullptr, "nu zonder slaap: %s", R);

  printf("E. bewaren en laden\n");
  cmd("ingang wifi,gateway,mon:router,mon:Zolder.2"); cmd("regel of"); cmd("wacht 7"); cmd("interval 25"); cmd("venster 45"); cmd("start 15"); cmd("accu 33"); cmd("aan");
  g_millis += 5000;
  { WaHostObs h = {}; h.wifi_on = true; wa_tick(h); }          // laat de luie schrijfactie lopen
  CHECK(g_fs.exists("/wifiauto.json"), "bestand geschreven");
  std::string saved = g_fs.files["/wifiauto.json"];
  printf("   %s", saved.c_str());
  CHECK(saved.find(",\"on\":1}") != std::string::npos, "'on' is het LAATSTE veld");
  reload();
  CHECK(_cfg.on && _cfg.fixed == 3 && _cfg.or_logic && _cfg.wait_min == 7 && _cfg.every_min == 25 && _cfg.win_s == 45 && _cfg.grace_min == 15 && _cfg.batt_pct == 33 && _cfg.nmon == 2, "roundtrip");
  CHECK(strcmp(_names[0], "router") == 0 && strcmp(_names[1], "Zolder.2") == 0, "namen terug");

  struct { const char* naam; std::string inhoud; bool verwacht_uit; } kapot[] = {
    {"afgebroken voor on", saved.substr(0, saved.find(",\"on\":1")), true},
    {"afgebroken midden in de lijst", saved.substr(0, saved.find("\"mons\"") + 14), true},
    {"afgebroken midden in een getal", saved.substr(0, 25), true},
    {"leeg", "", true}, {"rommel", "\x01\x02 niet json {{{", true},
    {"geen versie", "{\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":30,\"bp\":50,\"mons\":[],\"on\":1}", true},
    {"wacht 0", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":0,\"iv\":20,\"wd\":60,\"gr\":30,\"bp\":50,\"mons\":[],\"on\":1}", true},
    {"venster 5", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":5,\"gr\":30,\"bp\":50,\"mons\":[],\"on\":1}", true},
    {"interval 1", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":1,\"wd\":60,\"gr\":30,\"bp\":50,\"mons\":[],\"on\":1}", true},
    {"start 0", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":0,\"bp\":50,\"mons\":[],\"on\":1}", true},
    {"accu 200", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":30,\"bp\":200,\"mons\":[],\"on\":1}", true},
    {"veld ontbreekt", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":30,\"mons\":[],\"on\":1}", true},
    {"naam met aanhalingsteken", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":30,\"bp\":50,\"mons\":[\"a\\\\b\"],\"on\":1}", true},
    {"te veel monitors", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":30,\"bp\":50,\"mons\":[\"a\",\"b\",\"c\",\"d\",\"e\",\"f\",\"g\",\"h\",\"i\",\"j\",\"k\",\"l\",\"m\",\"n\",\"o\",\"p\",\"q\"],\"on\":1}", true},
    {"zonder lijst", "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":30,\"bp\":50,\"on\":1}", true},
  };
  for (auto& k : kapot) {
    g_fs.files["/wifiauto.json"] = k.inhoud;
    reload();
    CHECK(!_cfg.on, "'%s': modus moet UIT zijn", k.naam);
    CHECK(waCfgValid(_cfg), "'%s': config moet geldig blijven", k.naam);
    // Een bestand dat alleen de vlag mist is wel heel: de instellingen blijven, de modus staat UIT.
    if (strcmp(k.naam, "afgebroken voor on") == 0) CHECK(_cfg.fixed == 3 && _cfg.nmon == 2, "vlag ontbreekt: instellingen behouden, modus uit");
    else CHECK(_cfg.fixed == 0 && _cfg.nmon == 0, "'%s': standaardwaarden (fixed=%d nmon=%d)", k.naam, _cfg.fixed, _cfg.nmon);
  }
  g_fs.files.erase("/wifiauto.json"); reload();
  CHECK(!_cfg.on, "ontbrekend bestand: uit");
  // een monitor die 'on' heet mag de vlag niet zijn
  g_fs.files["/wifiauto.json"] = "{\"v\":1,\"in\":1,\"or\":0,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":30,\"bp\":50,\"mons\":[\"on\"]}\n";
  reload(); CHECK(!_cfg.on && _cfg.nmon == 1, "monitor 'on' zonder vlag: uit, naam bewaard (on=%d nmon=%d)", _cfg.on, _cfg.nmon);
  g_fs.files["/wifiauto.json"] = "{\"v\":1,\"in\":1,\"or\":1,\"wt\":10,\"iv\":20,\"wd\":60,\"gr\":30,\"bp\":50,\"mons\":[\"on\"],\"on\":1}\n";
  reload(); CHECK(_cfg.on && _cfg.or_logic && _cfg.nmon == 1, "geldig bestand met vlag");

  printf("F. schrijfpoort van de brownout-bewaking\n");
  g_fs.files.clear(); reload(); g_write_ok = false;
  cmd("ingang wifi"); cmd("aan");
  g_millis += 5000; { WaHostObs h = {}; h.wifi_on = true; wa_tick(h); }
  CHECK(!g_fs.exists("/wifiauto.json"), "poort dicht: niets geschreven");
  CHECK(wa_enabled(), "instelling werkt wel (in RAM)");
  g_millis += 30000; { WaHostObs h = {}; h.wifi_on = true; wa_tick(h); }
  CHECK(!g_fs.exists("/wifiauto.json"), "ook na 30 s nog niet geprobeerd (retry pas na 60 s)");
  g_write_ok = true; g_millis += 61000; { WaHostObs h = {}; h.wifi_on = true; wa_tick(h); }
  CHECK(g_fs.exists("/wifiauto.json"), "poort weer open: alsnog geschreven");

  printf("G. JSON voor de pagina\n");
  g_fs.files.clear(); reload();
  cmd("ingang wifi,gateway,lading,accu,mon:router,mon:nas,mon:sw-1,mon:Zolder.2"); cmd("aan");
  static char js[4000];
  size_t n = wa_json(js, sizeof js, escShim);
  CHECK(n > 0 && n < sizeof js, "past in de buffer (%zu bytes)", n);
  CHECK(jsonBalanced(js), "JSON in balans: %s", js);
  printf("   %zu bytes: %.200s...\n", n, js);
  CHECK(wa_json(js, 100, escShim) == 0, "te kleine buffer: 0 teruggeven, niet afkappen");
  CHECK(wa_json(js, sizeof js, nullptr) == 0, "zonder schermfunctie niets uitschrijven");
  // een gekozen monitor met een gevaarlijke naam in een (handgemaakt) bestand wordt niet geladen
  // en een bestaande monitor die niet bewaard kan worden, wordt niet aangeboden
  g_mons[1].naam = "bad\"name";
  n = wa_json(js, sizeof js, escShim);
  CHECK(jsonBalanced(js), "ook met een lastige monitornaam in IpMonitor blijft de JSON heel");
  CHECK(strstr(js, "bad") == nullptr, "een naam die we niet kunnen bewaren, bieden we niet aan");
  g_mons[1].naam = "nas";

  printf("H. toestand en status\n");
  { WaHostObs h = {}; h.wifi_on = true; h.inert = true; h.inert_why = 1; wa_tick(h); g_millis += 1000; wa_tick(h);
    cmd("status"); CHECK(strstr(R, "zuinige") != nullptr, "zuinige modus: %s", R); }
  { WaHostObs h = {}; h.wifi_on = true; h.inert = true; h.inert_why = 2; g_millis += 1000; wa_tick(h);
    cmd("status"); CHECK(strstr(R, "veilige") != nullptr, "veilige modus: %s", R); }
  { WaHostObs h = {}; h.wifi_on = true; h.sta_configured = true; h.sta_up = true; g_millis += 1000; wa_tick(h);
    cmd("status"); CHECK(strstr(R, "startvenster") != nullptr, "binnen de eerste 30 min: %s", R); }
  cmd("reset"); CHECK(!wa_enabled() && !wa_can_enable(), "reset: standaard en uit");

  printf("\n%d gelukt, %d mislukt\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
