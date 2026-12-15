// Host-test van de PowerWatch-onderdelen voor de beheerpagina: pw_detail_json() (GET /api/pw),
// pw_command_web() (POST /api/pw), en de meldingen naar AlertLog. PowerWatch.cpp wordt
// meegecompileerd (run_tests.sh kopieert hem naar een tijdelijke map zodat de schim van
// MyMesh.h gevonden wordt) met schimmen voor de mesh en BrownOut.

#include "PowerWatch.h"
#include "BrownOut.h"
#include "AlertLog.h"
#include "MyMesh.h"

unsigned long g_millis = 0;
SerialShim Serial;
static bool g_write_ok = true;
static uint16_t g_mv = 4100; static bool g_known = true, g_charging = false; static uint8_t g_pct = 80;
bool brn_allow_write(const char*) { return g_write_ok; }
uint16_t brn_mv() { return g_mv; }
uint8_t brn_pct() { return g_pct; }
bool brn_known() { return g_known; }
bool brn_charging() { return g_charging; }

#include "PowerWatch.cpp"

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
static fs::FS g_fs; static MyMesh g_mesh;
static char R[200];
static bool cmd(const char* c) { memset(R, 0, sizeof R); return pw_command_web(c, R, 155); }
static void tick(unsigned long ms) { g_millis += ms; pw_loop(); }

int main() {
  pw_begin(g_fs, &g_mesh);
  static char buf[3000];

  printf("A. GET /api/pw\n");
  size_t n = pw_detail_json(buf, sizeof buf, jsonEsc);
  CHECK(n > 0 && has(buf, "\"pw\":{\"on\":1") && has(buf, "\"dests\":[]") && has(buf, "\"chan\":{\"on\":0,\"label\":\"\"}") && has(buf, "\"hist\":[") && has(buf, "\"histmin\":15"), "begin: %.200s", buf);
  dump("pw_begin", buf);
  cmd("naar aabbccddeeff,112233445566"); CHECK(has(R, "OK"), "naar: %s", R);
  cmd("kanaal #test"); CHECK(has(R, "OK"), "kanaal: %s", R);
  n = pw_detail_json(buf, sizeof buf, jsonEsc);
  CHECK(has(buf, "\"dests\":[\"aabbccddeeff\",\"112233445566\"]") && has(buf, "\"chan\":{\"on\":1,\"label\":\"#test\"}") && has(buf, "\"dest\":2,\"chan\":1"), "bestemmingen: %.300s", buf);
  dump("pw_dest", buf);
  CHECK(pw_detail_json(buf, 100, jsonEsc) == 0 && pw_detail_json(buf, sizeof buf, nullptr) == 0, "te klein/geen esc");
  for (size_t sz = 250; sz < 700; sz += 37) { char kb[800]; memset(kb, 'Z', sizeof kb); size_t r = pw_detail_json(kb, sz, jsonEsc); if (r) { CHECK(r < sz && kb[r] == 0 && kb[r - 1] == '}', "buffer %zu", sz); } }
  // het label komt uit een commando; laat een lastig label door jsonEsc lopen
  strncpy(_chan_label, "a\"b\\c\xC3\xBC", sizeof(_chan_label) - 1);
  n = pw_detail_json(buf, sizeof buf, jsonEsc);
  CHECK(has(buf, "a\\\"b\\\\c\xC3\xBC"), "label geschermd: %.250s", buf);
  dump("pw_label", buf);
  cmd("kanaal #test");

  printf("B. POST /api/pw schrijft niet op de webtaak\n");
  size_t files = g_fs.files.size(); g_fs.files.clear(); files = 0;
  cmd("val 77"); CHECK(has(R, "OK") && _drop_mv == 77, "val: %s (%u)", R, _drop_mv);
  CHECK(g_fs.files.size() == 0, "NIETS naar flash op de webtaak (%zu bestanden)", g_fs.files.size());
  tick(1);
  CHECK(g_fs.exists("/mmvoed.json"), "pw_loop schrijft hem in de hoofdlus");
  CHECK(g_fs.files["/mmvoed.json"].find("\"drop\":77") != std::string::npos, "en met de nieuwe waarde");
  g_fs.files.clear(); g_write_ok = false; cmd("terug 55"); tick(1); tick(1);
  CHECK(g_fs.files.size() == 0 && _dirty, "poort dicht: niet geschreven, blijft in de wachtrij");
  g_write_ok = true; tick(1);
  CHECK(g_fs.exists("/mmvoed.json") && !_dirty, "poort open: alsnog geschreven");
  // het CLI-pad (hoofdlus) blijft direct schrijven
  g_fs.files.clear(); char rr[160]; pw_handle_command("power hold 6", rr, sizeof rr);
  CHECK(g_fs.exists("/mmvoed.json"), "de gewone aanroep (CLI) schrijft zoals voorheen meteen");
  cmd("hold 5");
  for (const char* c : {"", "on", "uit", "min 3300", "min uit", "helling uit", "herhaal 2", "naar uit", "kanaal uit", "verloop", "foutief", "val abc"}) { cmd(c); CHECK(strlen(R) <= 154, "antwoord op '%s' <=154", c); }
  cmd("naar aabbccddeeff"); cmd("kanaal #test"); cmd("on");

  printf("C. test en meldingen\n");
  alog_reset(); g_mesh.dm_calls = g_mesh.ch_calls = 0;
  cmd("test"); CHECK(has(R, "klaar"), "test staat klaar: %s", R);
  CHECK(g_mesh.dm_calls == 0 && g_mesh.ch_calls == 0, "op de webtaak is NIETS verstuurd");
  tick(10);
  CHECK(g_mesh.dm_calls == 1 && g_mesh.ch_calls == 1, "de hoofdlus verstuurt (%d/%d)", g_mesh.dm_calls, g_mesh.ch_calls);
  CHECK(alog_count() == 1, "en logt het (%d)", alog_count());
  static char ab[3000]; alog_json(ab, sizeof ab, jsonEsc, g_millis);
  CHECK(has(ab, "\"src\":\"power\"") && has(ab, "\"via\":\"beide\"") && has(ab, "test voedingsbewaking"), "via beide: %.200s", ab);

  // echte storing: opwarmen, dan een daling die blijft
  printf("D. storing en herstel komen in de ring\n");
  alog_reset(); g_mesh.dm_calls = g_mesh.ch_calls = 0; g_mv = 4100;
  _last_meld = 0;
  for (int i = 0; i < 25; i++) tick(30000);                 // 12,5 min: opwarmen klaar
  CHECK(_state == PW_NET, "toestand: net (%d)", (int)_state);
  g_mv = 4000;
  for (int i = 0; i < 25; i++) tick(30000);
  CHECK(_state == PW_BATT, "toestand: geen lading (%d)", (int)_state);
  CHECK(g_mesh.dm_calls >= 1, "de melding is verstuurd (%d)", g_mesh.dm_calls);
  alog_json(ab, sizeof ab, jsonEsc, g_millis);
  CHECK(has(ab, "GEEN LADING MEER") && has(ab, "\"ok\":0") && has(ab, "\"via\":\"beide\""), "storing in de lijst: %.250s", ab);
  dump("pw_alert_storing", ab);
  g_mv = 4120; g_charging = true;
  for (int i = 0; i < 25; i++) tick(30000);
  alog_json(ab, sizeof ab, jsonEsc, g_millis);
  CHECK(_state == PW_NET && has(ab, "lading terug") && count(ab, "\"ok\":1") >= 1, "herstel in de lijst: %.250s", ab);
  dump("pw_alert_herstel", ab);

  printf("E. geen bestemming: de melding staat er toch (via niet)\n");
  alog_reset(); g_mesh.dm_calls = 0; g_charging = false;
  cmd("naar uit"); cmd("kanaal uit"); _last_meld = 0;
  g_mv = 3900;
  for (int i = 0; i < 25; i++) tick(30000);
  alog_json(ab, sizeof ab, jsonEsc, g_millis);
  CHECK(has(ab, "\"via\":\"niet\"") && count(ab, "GEEN LADING MEER") == 1, "zonder bestemming eenmaal gelogd als niet bezorgd: %d keer", count(ab, "GEEN LADING MEER"));

  printf("\n%d gelukt, %d mislukt\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
