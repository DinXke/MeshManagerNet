#pragma once

#include <Arduino.h>
#include <FS.h>

#include "WifiAutoLogic.h"

/* ============================================================================
 * WifiAuto -- de energiemodus 'netuitval': de node zet zijn wifi (hotspot EN
 * client) zelf uit als het netwerk weg is, kijkt periodiek of het terug is, en
 * zet wifi weer aan zodra dat zo is.
 *
 * DIT BESTAND IS DE HARDWAREKANT; de beslissing zit in WifiAutoLogic.h. Hier:
 *   - de ingangen meten (wifi-verbinding, een eigen gateway-ping, PowerWatch,
 *     de accu, de gekozen IpMonitor-monitors) en als WaTri aan de beslisser geven
 *   - de instellingen bewaren in /wifiauto.json, en die lezen
 *   - de CLI ('netuitval ...') en de JSON voor de beheerpagina
 * Wat NIET hier zit: de aanroepen die wifi echt aan- of uitzetten. Die doet
 * MeshManagerNet.cpp (wifiSleep()/wifiWake()), op grond van wat wa_tick()
 * teruggeeft. Zo is er maar EEN mechanisme dat wifi uitzet, en dat is het
 * bestaande.
 *
 * Een tweede, concurrerend mechanisme is er niet: deze modus is een verfijning
 * van 'altijd bereikbaar' (PWR_ALWAYS). Staat de node op 'zuinig', dan doet
 * dit niets ('inert'), en andersom: de keuze voor 'altijd' of 'zuinig' via de
 * CLI of de site zet deze modus uit.
 *
 * Alle drie de veiligheidsregels uit het ontwerp staan hieronder en in de
 * logica: bij twijfel blijft wifi AAN; wifi gaat nooit uit tijdens een
 * firmware-update, geforceerd venster of veilige modus; een regel zonder
 * ingang doet niets.
 * ==========================================================================*/

/* Wat MeshManagerNet.cpp bij elke aanroep meegeeft. Alleen feiten; de
 * beslissingen over wat 'inert' of 'blocked' betekent zijn aan de aanroeper,
 * want die kent _safe_mode, isForced(), _fw.active en fwu_busy(). */
struct WaHostObs {
  bool    inert;           // zuinige of veilige modus: niet van ons
  uint8_t inert_why;       // 1 = zuinige modus, 2 = veilige modus
  bool    blocked;         // wifi on <min>, firmware-upload, herstart gepland, FwUpdate bezig
  bool    wifi_on;         // de radio staat aan (niet in slaap)
  bool    sta_up;          // verbonden met het thuisnetwerk
  bool    sta_configured;  // er is een SSID ingesteld
};

/* Leest /wifiauto.json. Ontbreekt of corrupt het bestand: alles standaard en de
 * modus UIT. */
void wa_begin(fs::FS& fs);

/* Elke hoofdlusronde aanroepen, vlak voor de rest van powerLoop(). Doet zelf
 * hoogstens eens per halve seconde iets. Geeft terug wat de hardware moet
 * doen; zet wifi nooit zelf aan of uit. */
WaAct wa_tick(const WaHostObs& h);

/* True zolang wij wifi bewust uit houden (fase SLEEP). De powerLoop moet hem dan
 * NIET wakker maken. */
bool wa_holds_off();

/* True tijdens een luistervenster: dan zet de toestandsmachine geen hotspot op. */
bool wa_in_window();

bool wa_enabled();          // de modus is gekozen
uint8_t wa_phase();         // WaPhase: 0 niet actief, 1 wacht, 2 wifi uit, 3 luistervenster
uint8_t wa_inert();         // 0 actief, 1 zuinige modus, 2 veilige modus (alleen zinvol als de modus aan staat)
bool wa_can_enable();       // er is minstens een ingang gekozen

/* Aan/uit. Aanzetten kan alleen met minstens een ingang (false anders). Uit kan
 * altijd, ook als wifi nu uit staat: de modus houdt hem dan niet meer vast. */
bool wa_set_on(bool on);

/* De hele 'netuitval ...'-familie; `rest` is alles na het woord 'netuitval'.
 * Zelfde afspraak als ipm_command(): een parser voor de seriele CLI, de
 * telnetconsole, de beheerpagina en de DM's over de mesh. Antwoorden passen
 * binnen `max` (155) tekens. */
bool wa_command(const char* rest, char* reply, size_t max);

/* De instellingen en de toestand als JSON voor de beheerpagina (GET
 * /api/netuitval). Geeft het aantal tekens, 0 als het niet paste. */
typedef void (*WaEscFn)(char* dest, size_t max, const char* src);
size_t wa_json(char* out, size_t max, WaEscFn esc);

/* Een Nederlandse regel: wat doet de modus NU. */
void wa_status_nl(char* out, size_t max);
