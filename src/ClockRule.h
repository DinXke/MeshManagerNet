#pragma once

#include <stdint.h>

/* ============================================================================
 * ClockRule -- de ENE regel waarmee deze node zijn eigen klok wijzigt, los van
 * wie de tijd aanlevert (de statussite via MQTT, of NTP).
 *
 * DE HARDE REGEL. Onze adverts dragen deze klok, en elke node die ons kent
 * verwerpt een advert die niet vooruit gaat. Een klok die TERUG gezet wordt maakt
 * de repeater onzichtbaar, en op een dak is dat alleen met een bezoek te
 * herstellen. Dus: de klok gaat alleen VOORUIT, nooit terug, ook niet een beetje.
 * Wie dit bestand wijzigt, wijzigt dat voor de site-tijd en voor NTP tegelijk --
 * en de host-test (test/host_wifiauto/) bewaakt het met een mutatietest.
 *
 * De drie constanten stonden tot 2.19.0 in MeshManagerNet.cpp; ze staan hier zodat
 * de regel zonder hardware te testen is.
 * ==========================================================================*/

/* Het venster waarin een tijd geloofd wordt, of hij nu van de site komt of van
 * NTP. De ondergrens is niet versiering: een bord dat nooit de tijd kreeg
 * begint bij zijn bouwdatum. MeshCore 1.17 startte een koude klok op 15 mei 2024;
 * MeshCore 1.19 doet dat op 1 maart 2026. De ondergrens staat daarom op
 * 1 juni 2026, een paar maanden NA de nieuwste koude start, zodat 'deze klok is
 * nooit gezet' een eenvoudige vergelijking blijft en een koude 1.19-start niet
 * voor een echte tijd wordt aangezien (en dan aan gemonitorde nodes wordt
 * doorgegeven). Rekensom: 1 jan 2026 = 1767225600; plus 151 dagen (jan t/m mei:
 * 31+28+31+30+31) x 86400 = 13046400 -> 1780272000.
 *
 * Het plafond vangt alleen onzin: milliseconden die in 32 bit zijn afgekapt, een
 * veld dat verkeerd is ingelezen, een typefout met een cijfer te veel. */
#define CLOCK_MIN_EPOCH  1780272000UL   // 2026-06-01 00:00:00 UTC
#define CLOCK_MAX_EPOCH  4102444800UL   // 2100-01-01 00:00:00 UTC

/* Kleinste verschil waarvoor we aan onze eigen klok komen. Een seconde of twee is
 * de meting en niet de drift; daarvoor stappen maakt van een gezonde klok een
 * stroom zinloze correcties in het logboek. */
#define CLOCK_OWN_MIN_STEP_S  5

enum ClkRes {
  CLK_GEZET_KOUD = 0,   // de klok stond niet; nu gezet
  CLK_BIJGEZET   = 1,   // vooruit gezet
  CLK_GELIJK     = 2,   // verschil kleiner dan CLOCK_OWN_MIN_STEP_S, niets gedaan
  CLK_VOOR       = 3,   // onze klok loopt voor; NIET teruggezet
  CLK_BUITEN     = 4,   // aangeleverde tijd buiten het venster
  CLK_GEEN_MESH  = 5    // er is (nog) geen klok om te zetten
};

inline bool clkPlausible(uint32_t epoch) {
  return epoch >= CLOCK_MIN_EPOCH && epoch < CLOCK_MAX_EPOCH;
}

/* Wat er met `epoch` moet gebeuren, gegeven onze klok `now`. De aanroeper zet de
 * klok ALLEEN bij CLK_GEZET_KOUD of CLK_BIJGEZET.
 *
 * `strict` (NTP): nooit een klok zetten die niet vooruit gaat, ook niet als onze
 * eigen klok er onbetrouwbaar uitziet. De site-tijd behoudt het oudere gedrag: een
 * klok buiten het venster (nooit gezet, of onzin) wordt altijd gezet. Het enige
 * verschil zit in een klok BOVEN het plafond (na 2100): daar zou 'terugzetten' voor
 * NTP tegen de harde regel ingaan.
 *
 * Invariant (getest): bij strict wordt de klok nooit gezet tenzij epoch > now. */
inline ClkRes clkDecide(uint32_t now, uint32_t epoch, bool have_clock, bool strict) {
  if (!clkPlausible(epoch)) return CLK_BUITEN;
  if (!have_clock)          return CLK_GEEN_MESH;
  /* 64 bit, niet (int32_t)(epoch - now): twee tijden binnen het venster kunnen meer dan
   * 68 jaar uit elkaar liggen (2026 en 2100), en dan klapt een 32-bit verschil om en
   * ziet 'ver terug' eruit als 'ver vooruit' -- precies de fout die deze regel moet
   * voorkomen. Gevonden door de brute-krachttest. */
  int64_t delta = (int64_t)epoch - (int64_t)now;
  if (strict && delta < 0) return CLK_VOOR;      // de harde regel, ook als onze klok er onbetrouwbaar uitziet
  if (!clkPlausible(now)) return CLK_GEZET_KOUD; // klok stond niet (of is onzin): de sprong is de bedoeling
  if (delta < 0) return CLK_VOOR;
  if (delta < CLOCK_OWN_MIN_STEP_S) return CLK_GELIJK;
  return CLK_BIJGEZET;
}
