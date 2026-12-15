#pragma once

#include <Arduino.h>
#include <FS.h>

#include "ClockRule.h"
#include "SntpLogic.h"

/* ============================================================================
 * NtpClient -- zet de klok van deze node via SNTP, zonder ooit aan de harde
 * regel te komen: de klok gaat alleen VOORUIT (zie ClockRule.h).
 *
 * Een handmatige, niet-blokkerende client: een UDP-vraag op poort 123, het
 * antwoord ontleden, een deadline in een toestandsmachine. NIET esp_sntp of
 * configTime(): die zetten de systeemtijd in beide richtingen. De tijd die hier
 * uitkomt gaat door dezelfde klokregel als de tijd van de statussite (de hook
 * ntp_set_apply() wijst naar MeshManagerNet.cpp, die clkDecide() gebruikt);
 * een time-out of een slecht antwoord is 'geen uitslag' en zet nooit iets.
 *
 * DNS gaat via de plekken van IpMonitor (ipm_dns_*): dezelfde niet-blokkerende
 * weg als de monitors, geen tweede.
 *
 * WANNEER: na elke nieuwe wifi-verbinding (ook na een herstart), een paar
 * seconden later; daarna elke `iv` uur (0 = alleen na het verbinden). Mislukt het:
 * vier pogingen met 1, 5 en 30 minuten ertussen, dan wachten op het volgende
 * interval. Het schema staat in SntpLogic.h en is op de pc getest.
 *
 * WIFI-UIT-MODUS (netuitval, WifiAuto). Deze client draait alleen terwijl wifi
 * toch aan staat. Hij vraagt nooit om wifi aan te houden en rekt een luistervenster
 * niet op; valt wifi weg midden in een poging, dan is dat geen mislukking.
 * ==========================================================================*/

#define NTP_SRV_MAX      40
#define NTP_SRV_DEFAULT  "pool.ntp.org"

/* Past een gevonden tijd toe op de klok. Geeft een ClkRes en zet *delta op het
 * verschil in seconden (positief = wij liepen achter). MOET door clkDecide() met
 * strict=true gaan; zie MeshManagerNet.cpp. */
typedef int (*NtpApplyFn)(uint32_t epoch, long* delta);
typedef void (*NtpEscFn)(char* dest, size_t max, const char* src);

struct NtpHostObs {
  bool wifi_up;   // verbonden met het thuisnetwerk (niet: wifi bewust uit)
  bool inert;     // veilige modus: niets doen
};

/* Leest /ntp.json. Ontbreekt of corrupt het bestand: de standaard (aan,
 * pool.ntp.org, elke 24 u, geen gateway-terugval). `armed` false (veilige modus):
 * geladen, niet actief, en niets teruggeschreven. */
void ntp_begin(fs::FS& fs, bool armed);
void ntp_set_apply(NtpApplyFn fn);

/* Elke hoofdlusronde, ook als wifi uit is (dan breekt hij een lopende poging
 * af). Blokkeert nooit: hoogstens een sendto() of een paar recvfrom()'s. */
void ntp_loop(const NtpHostObs& h);

/* De hele 'ntp ...'-familie; `rest` is alles na het woord 'ntp'. Antwoorden
 * <= 154 tekens. Schrijft nooit zelf naar flash: dat gebeurt uitgesteld. */
bool ntp_command(const char* rest, char* reply, size_t max);

/* De instelling en de toestand als JSON (GET /api/ntp). `clock_ok` en `clock_now`
 * geeft de aanroeper mee (die kent de klok). Alle tekst via `esc`. 0 = past niet. */
size_t ntp_json(char* out, size_t max, NtpEscFn esc, bool clock_ok, uint32_t clock_now);

/* Voor de statistiek en het overzicht: seconden sinds de laatste GELUKTE
 * uitwisseling (-1 = nooit sinds de start). */
long ntp_last_ok_ago_s();
