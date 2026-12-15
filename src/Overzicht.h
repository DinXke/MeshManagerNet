#pragma once

#include <stdint.h>
#include <stddef.h>
#include "AlertLog.h"

/* ============================================================================
 * Overzicht -- het samengestelde antwoord voor de landingstab van de
 * beheerpagina (GET /api/overzicht), en het OORDEEL daarin.
 *
 * WAAROM HET OORDEEL IN DE FIRMWARE STAAT. Een pagina die uit vijf losse
 * antwoorden zelf moet opmaken of "alles in orde" is, heeft vijf plekken waar
 * die regels uit elkaar kunnen lopen -- en een tweede stel regels naast die in
 * de CLI en in de alarmen. Hier staat het in een paar vaste regels, op een
 * plek, en de pagina toont alleen wat de node zegt. De regels staan ook in
 * API-GUI.md; wie ze wijzigt wijzigt ook dat bestand en de host-test.
 *
 * Geen Arduino-afhankelijkheden: de aanroeper (MeshManagerNet.cpp) verzamelt de
 * feiten in een OvzIn, zodat de regels en de JSON op de pc te testen zijn.
 * ==========================================================================*/

enum OvzSev { OVZ_SEV_AANDACHT = 2, OVZ_SEV_STORING = 3 };

struct OvzReason {
  const char* code;     // vaste tekst, nooit van buiten
  uint8_t     sev;      // OvzSev
  int         n;        // getal bij de reden, -1 = geen
  char        s[16];    // tekst bij de reden ("" = geen)
};
#define OVZ_MAX_REASONS 10

struct OvzIn {
  bool     safe;
  char     name[40];
  char     ver[16];
  char     env[48];
  uint32_t up_s;
  uint32_t heap;

  uint8_t  wifi_st;       // 0 ok, 1 ap, 2 try, 3 off
  bool     wifi_lost;     // thuisnetwerk > 60 s niet bereikt, met SSID, wifi niet bewust uit
  char     ssid[40];
  int      rssi;
  char     ip[20];

  bool     bat_known;
  uint16_t bat_mv;
  uint8_t  bat_pct;

  bool     pw_on;
  uint8_t  pw_st;         // 0 opwarmen, 1 laden, 2 geen lading
  uint32_t pw_since;

  uint8_t  mode;          // 0 altijd, 1 zuinig, 2 netuitval
  bool     na_on;
  uint8_t  na_ph;
  uint8_t  na_inert;

  bool     ipm_on;
  int      ipm_n;
  int      ipm_down;

  bool     mqtt_down;     // MQTT aan, broker ingesteld, geen verbinding
  int      nb;

  bool     upd_new;
  char     upd_ver[16];

  /* De klok. clk_ok = onze klok is plausibel (ClockRule.h); clk_src 0 nog niet
   * vergeleken sinds de start, 1 site, 2 ntp; clk_delta het verschil van de laatste
   * vergelijking in seconden (positief = wij liepen achter); clk_ago seconden sinds
   * die vergelijking, -1 = nooit sinds de start. */
  bool     clk_ok;
  uint8_t  clk_src;
  long     clk_delta;
  long     clk_ago;
};

/* Na zoveel seconden zonder vergelijking met een tijdbron, terwijl wifi aan staat,
 * vraagt het overzicht aandacht. Drie dagen: NTP loopt per dag en de site ook;
 * drie dagen stilte betekent dat beide niet werken. */
#define OVZ_KLOK_OUD_S (3L * 86400L)

/* Drempels van het oordeel. */
#define OVZ_BAT_KRITIEK 20
#define OVZ_BAT_LAAG    40

/* De regels. Vult `r` (zwaarste eerst), geeft het aantal. `oordeel` krijgt
 * "ok", "aandacht" of "storing". Staat 1:1 in API-GUI.md. */
int ovz_verdict(const OvzIn& in, OvzReason* r, int max, const char** oordeel);

/* Het volledige antwoord. Alle tekst via `esc`. 0 = past niet / geen esc.
 * De meldingen (laatste 5) komen uit AlertLog; passen ze niet allemaal, dan
 * wordt er afgekapt en staat "trunc":1. */
size_t ovz_json(char* out, size_t max, const OvzIn& in, AlogEscFn esc, uint32_t now_ms);

/* Eén rij van GET /api/contacts. `min` = minuten geleden, -1 = onbekend. */
size_t ovz_contact_row(char* out, size_t max, bool first, const char* hex12, const char* naam,
                       uint8_t type, long min, bool live, AlogEscFn esc);
