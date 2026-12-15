#pragma once

#include <stdint.h>
#include <stddef.h>

/* ============================================================================
 * AlertLog -- de laatste meldingen van deze node, in RAM.
 *
 * WAAROM DIT BESTAAT. De IP-bewaking, de voedingsbewaking en de netuitvalmodus
 * sturen meldingen de lucht in, en daarna was er nergens meer te zien dat ze
 * verstuurd waren, aan wie, of dat ze aankwamen: alleen tellers ('alerts',
 * 'undeliv') en een regel op Serial. Een beheerpagina die vraagt "wat is er de
 * laatste tijd gemeld?" had geen antwoord. Dit is dat antwoord.
 *
 * WAT HET NIET IS. Geen logboek dat een herstart overleeft. De ring zit in RAM
 * en dat is een ontwerpkeuze: een melding die alleen bestaat omdat hij naar
 * flash geschreven is, is een melding die de brownout-poort en de slijtage van
 * SPIFFS op een zonnenode tegen zich krijgt. DIT BESTAND KENT GEEN
 * BESTANDSSYSTEEM -- geen FS.h, geen open(), geen File. Dat is te zien aan de
 * includes en wordt door de host-test bewaakt.
 *
 * Geen Arduino-afhankelijkheden: alleen stdint/stdio/string, zodat dezelfde
 * code op de pc getest wordt (test/host_wifiauto/). De aanroeper geeft de tijd
 * (millis) zelf mee.
 * ==========================================================================*/

#define ALOG_MAX         20      // meldingen in de ring
#define ALOG_NAME_MAX    20
#define ALOG_TEXT_MAX    120

enum AlogSrc { ALOG_IPMON = 0, ALOG_POWER = 1, ALOG_NETUITVAL = 2 };

/* Waarlangs de melding de deur uit ging. NIET = er is geprobeerd te versturen
 * en het is nergens gelukt (ook: geen bestemming ingesteld). GEEN = het is een
 * lokale gebeurtenis die geen bestemming heeft (netuitval). */
enum AlogVia { ALOG_VIA_NIET = 0, ALOG_VIA_DM = 1, ALOG_VIA_KANAAL = 2, ALOG_VIA_BEIDE = 3, ALOG_VIA_GEEN = 4 };

/* Dezelfde vorm als jsonEsc() in MeshManagerNet.cpp. */
typedef void (*AlogEscFn)(char* dest, size_t max, const char* src);

/* Optioneel: geeft de epoch-seconden van de node-klok, of 0 als die niet
 * geldig is. Zonder wordt `t` altijd 0. */
typedef uint32_t (*AlogClockFn)();
void alog_set_clock(AlogClockFn fn);

/* Een melding erbij. `hersteld` = de weer-in-orde-melding. Blokkeert nooit,
 * schrijft nergens heen behalve in de ring. Veilig vanuit de hoofdlus terwijl
 * de webserver leest. */
void alog_add(uint8_t src, const char* naam, const char* tekst, bool hersteld,
              uint8_t via, uint32_t now_ms);

/* Hoeveel er nu in de ring zitten (0..ALOG_MAX), en het totaal sinds boot. */
int      alog_count();
uint32_t alog_total();

/* De array-inhoud "{...},{...}" van de laatste `limit` meldingen, nieuwste
 * eerst, ZONDER de omsluitende haken. Past er niet alles, dan wordt er op een
 * heel element afgekapt en staat *truncated op true. Geeft het aantal
 * geschreven tekens (0 als zelfs het eerste element niet paste en er wel een
 * was) en zet *written op het aantal elementen. */
size_t alog_rows_json(char* out, size_t max, int limit, AlogEscFn esc, uint32_t now_ms,
                      int* written, bool* truncated);

/* Het volledige antwoord van GET /api/alerts. 0 = niets (te kleine buffer
 * of geen esc). Nooit een half object. */
size_t alog_json(char* out, size_t max, AlogEscFn esc, uint32_t now_ms);

/* Voor tests. */
void alog_reset();
