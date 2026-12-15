#include "Overzicht.h"

#include <stdio.h>
#include <string.h>

static void add(OvzReason* r, int* n, int max, const char* code, uint8_t sev, int num, const char* s) {
  if (*n >= max) return;
  r[*n].code = code;
  r[*n].sev = sev;
  r[*n].n = num;
  r[*n].s[0] = 0;
  if (s) { strncpy(r[*n].s, s, sizeof(r[*n].s) - 1); r[*n].s[sizeof(r[*n].s) - 1] = 0; }
  (*n)++;
}

int ovz_verdict(const OvzIn& in, OvzReason* r, int max, const char** oordeel) {
  int n = 0;
  /* Eerst alles met ernst 3 (storing), dan ernst 2: zo staat de lijst al op
   * volgorde en hoeft er niet gesorteerd te worden. */
  if (in.safe)                                  add(r, &n, max, "veilige_modus", OVZ_SEV_STORING, -1, nullptr);
  if (in.pw_on && in.pw_st == 2)                add(r, &n, max, "geen_lading", OVZ_SEV_STORING, -1, nullptr);
  if (in.ipm_on && in.ipm_down > 0)             add(r, &n, max, "monitor_weg", OVZ_SEV_STORING, in.ipm_down, nullptr);
  if (in.wifi_lost)                             add(r, &n, max, "wifi_weg", OVZ_SEV_STORING, -1, nullptr);
  if (in.bat_known && in.bat_pct < OVZ_BAT_KRITIEK)
                                                add(r, &n, max, "accu_kritiek", OVZ_SEV_STORING, in.bat_pct, nullptr);
  if (in.upd_new)                               add(r, &n, max, "update", OVZ_SEV_AANDACHT, -1, in.upd_ver);
  if (in.bat_known && in.bat_pct >= OVZ_BAT_KRITIEK && in.bat_pct < OVZ_BAT_LAAG)
                                                add(r, &n, max, "accu_laag", OVZ_SEV_AANDACHT, in.bat_pct, nullptr);
  if (in.mode == 1)                             add(r, &n, max, "modus_zuinig", OVZ_SEV_AANDACHT, -1, nullptr);
  if (in.mode == 2 && in.na_on && !in.na_inert) add(r, &n, max, "modus_netuitval", OVZ_SEV_AANDACHT, -1, nullptr);
  if (in.mqtt_down)                             add(r, &n, max, "mqtt_weg", OVZ_SEV_AANDACHT, -1, nullptr);
  /* De klok. 'Nooit gezet' is een feit (onze eigen klok ligt buiten het venster), geen
   * onbekende. 'Te lang niet vergeleken' geldt alleen terwijl wifi aan staat: zonder
   * wifi kan geen van beide bronnen iets doen en is dat geen reden. Wie sinds de start
   * nog niet vergeleken heeft, wordt afgemeten aan de uptime. */
  if (!in.clk_ok)                               add(r, &n, max, "klok_niet_gezet", OVZ_SEV_AANDACHT, -1, nullptr);
  else if (in.wifi_st != 3) {
    long leeftijd = in.clk_ago >= 0 ? in.clk_ago : (long)in.up_s;
    if (leeftijd > OVZ_KLOK_OUD_S)              add(r, &n, max, "klok_niet_gesynchroniseerd", OVZ_SEV_AANDACHT, (int)(leeftijd / 86400L), nullptr);
  }

  const char* o = "ok";
  for (int i = 0; i < n; i++) {
    if (r[i].sev >= OVZ_SEV_STORING) { o = "storing"; break; }
    o = "aandacht";
  }
  if (oordeel) *oordeel = o;
  return n;
}

static const char* wifiNaam(uint8_t s) {
  return s == 0 ? "ok" : s == 1 ? "ap" : s == 2 ? "try" : "off";
}

size_t ovz_json(char* out, size_t max, const OvzIn& in, AlogEscFn esc, uint32_t now_ms) {
  if (out == nullptr || esc == nullptr || max < 600) return 0;
  OvzReason red[OVZ_MAX_REASONS];
  const char* oordeel = "ok";
  int nred = ovz_verdict(in, red, OVZ_MAX_REASONS, &oordeel);

  char e1[84], e2[36], e3[100], e4[84], e5[44];
  esc(e1, sizeof(e1), in.name);
  esc(e2, sizeof(e2), in.ver);
  esc(e3, sizeof(e3), in.env);
  esc(e4, sizeof(e4), in.ssid);
  esc(e5, sizeof(e5), in.ip);

  size_t p = 0;
  int r = snprintf(out, max, "{\"v\":1,\"oordeel\":\"%s\",\"red\":[", oordeel);
  if (r < 0 || (size_t)r >= max) return 0;
  p = (size_t)r;
  for (int i = 0; i < nred; i++) {
    char es[40];
    esc(es, sizeof(es), red[i].s);
    r = snprintf(out + p, max - p, "%s{\"c\":\"%s\",\"e\":%u", i ? "," : "", red[i].code, (unsigned)red[i].sev);
    if (r < 0 || (size_t)r >= max - p) return 0;
    p += (size_t)r;
    if (red[i].n >= 0) { r = snprintf(out + p, max - p, ",\"n\":%d", red[i].n); if (r < 0 || (size_t)r >= max - p) return 0; p += (size_t)r; }
    if (red[i].s[0]) { r = snprintf(out + p, max - p, ",\"s\":\"%s\"", es); if (r < 0 || (size_t)r >= max - p) return 0; p += (size_t)r; }
    if (max - p < 3) return 0;
    out[p++] = '}'; out[p] = 0;
  }

  char eu[40];
  esc(eu, sizeof(eu), in.upd_ver);
  r = snprintf(out + p, max - p,
    "],\"name\":\"%s\",\"ver\":\"%s\",\"env\":\"%s\",\"safe\":%u,\"up\":%lu,\"heap\":%lu,"
    "\"wifi\":{\"st\":\"%s\",\"ssid\":\"%s\",\"rssi\":%d,\"ip\":\"%s\"},"
    "\"bat\":{\"known\":%u,\"mv\":%u,\"pct\":%u},"
    "\"pw\":{\"on\":%u,\"st\":%u,\"since\":%lu},\"mode\":%u,"
    "\"na\":{\"on\":%u,\"ph\":%u,\"inert\":%u},"
    "\"ipm\":{\"on\":%u,\"n\":%d,\"down\":%d},\"nb\":%d,"
    "\"upd\":{\"new\":%u,\"ver\":\"%s\"},"
    "\"klok\":{\"ok\":%u,\"src\":\"%s\",\"d\":%ld,\"ago\":%ld},\"meld\":[",
    e1, e2, e3, in.safe ? 1u : 0u, (unsigned long)in.up_s, (unsigned long)in.heap,
    wifiNaam(in.wifi_st), e4, in.rssi, e5,
    in.bat_known ? 1u : 0u, (unsigned)in.bat_mv, (unsigned)in.bat_pct,
    in.pw_on ? 1u : 0u, (unsigned)in.pw_st, (unsigned long)in.pw_since, (unsigned)in.mode,
    in.na_on ? 1u : 0u, (unsigned)in.na_ph, (unsigned)in.na_inert,
    in.ipm_on ? 1u : 0u, in.ipm_n, in.ipm_down, in.nb,
    in.upd_new ? 1u : 0u, eu,
    in.clk_ok ? 1u : 0u, in.clk_src == 2 ? "ntp" : (in.clk_src == 1 ? "site" : "none"), in.clk_delta, in.clk_ago);
  if (r < 0 || (size_t)r >= max - p) return 0;
  p += (size_t)r;

  const size_t staart = 20;               // "],"trunc":1}" + nul
  if (max - p <= staart) return 0;
  int w = 0; bool tr = false;
  size_t rl = alog_rows_json(out + p, max - p - staart, 5, esc, now_ms, &w, &tr);
  p += rl;
  r = snprintf(out + p, max - p, "],\"trunc\":%u}", tr ? 1u : 0u);
  if (r < 0 || (size_t)r >= max - p) return 0;
  return p + (size_t)r;
}

size_t ovz_contact_row(char* out, size_t max, bool first, const char* hex12, const char* naam,
                       uint8_t type, long min, bool live, AlogEscFn esc) {
  if (out == nullptr || esc == nullptr || max == 0) return 0;
  char en[96 * 2 + 4], ek[32];
  esc(en, sizeof(en), naam ? naam : "");
  esc(ek, sizeof(ek), hex12 ? hex12 : "");
  int r = snprintf(out, max, "%s{\"k\":\"%s\",\"n\":\"%s\",\"t\":%u,\"min\":%ld,\"live\":%u}",
                   first ? "" : ",", ek, en, (unsigned)type, min, live ? 1u : 0u);
  if (r < 0 || (size_t)r >= max) return 0;
  return (size_t)r;
}
