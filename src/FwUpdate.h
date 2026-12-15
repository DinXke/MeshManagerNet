#pragma once

#include <Arduino.h>
#include <FS.h>

/* ============================================================================
 * FwUpdate -- kijken of er een nieuwere firmware op GitHub staat, dat melden,
 * en hem NA BEVESTIGING ophalen en wegschrijven.
 *
 * WAT DIT WEL EN NIET DOET. Het controleren gebeurt vanzelf (standaard eens
 * per dag); het INSTALLEREN nooit. Dat is geen voorzichtigheid maar de enige
 * houdbare afspraak voor een node op een dak: een automatische upgrade is een
 * beslissing die genomen wordt terwijl er niemand kijkt, en de node die het
 * resultaat laat zien hangt vier meter hoog. Deze module meldt dus, en
 * wacht -- op 'fwcheck install ja' over de mesh-CLI of op de knop met
 * bevestiging op de beheerpagina.
 *
 * ---------------------------------------------------------- de schrijfweg
 *
 * ER IS MAAR EEN SCHRIJFWEG. MeshManagerNet.cpp heeft al een volledige
 * OTA-weg (POST /api/fw): Update.begin() met de echte lengte, sha256 over de
 * bytes die werkelijk geschreven zijn, en pas daarna Update.end(true) -- de
 * ene handeling die de bootpartitie omzet. Deze module doet precies dezelfde
 * volgorde met dezelfde Update-instantie; wat er anders is, is alleen waar de
 * bytes vandaan komen (een HTTPS-stroom in plaats van een request body).
 *
 * Dat is met opzet geen tweede implementatie van de CONTROLE maar een tweede
 * BRON voor dezelfde controle. De drie dingen die het veilig maken staan
 * hieronder nog eens, want ze zijn de reden dat dit mag:
 *
 *   1. Update schrijft in de partitie waar we NIET uit draaien. Zolang
 *      Update.end(true) niet gelukt is, verandert er niets aan wat er boot.
 *   2. De sha256 wordt vergeleken VOOR end(true). Klopt hij niet, dan
 *      Update.abort() en deze node draait rustig door op wat hij al had.
 *   3. Er is altijd maar EEN schrijver. Loopt er een upload via /api/fw
 *      (Update.isRunning()), dan weigert deze module te beginnen, en
 *      andersom weigert /api/fw om dezelfde reden.
 *
 * ------------------------------------------------------- certificaten
 *
 * GitHub is HTTPS, en certificaatvalidatie is hier geen formaliteit: wie op
 * het netwerk een eigen antwoord kan geven, kan anders een eigen BEELD
 * aanbieden aan een node die dat beeld daarna UITVOERT. setInsecure() is
 * daarom geen optie, ook niet "even voor de test".
 *
 * Deze module gebruikt de VOLLEDIGE Mozilla-CA-bundel die in de ESP32-core
 * meegeleverd is (esp_crt_bundle, ~64 kB in flash, via
 * WiFiClientSecure::setCACertBundle). Niet een vastgepinde root van DigiCert,
 * hoewel dat vandaag voldoende zou zijn en 64 kB flash zou schelen:
 *
 *   - De assets staan op een ANDER domein dan de API. api.github.com stuurt
 *     door naar objects.githubusercontent.com, en dat is een eigen certificaat
 *     met een eigen keten die GitHub kan wisselen wanneer het ze uitkomt.
 *   - Een gepinde root verloopt. De dag dat die root vervangen wordt, kan deze
 *     node nooit meer een update ophalen -- en dat is precies de node die je
 *     niet meer kan bereiken om het te repareren.
 *
 * De bundel kost flash (ruim genoeg: twee app-partities van 6,4 MB) en geen
 * RAM in rust: hij staat in flash en alleen de keten die bij de handdruk hoort
 * wordt ingelezen. De prijs staat in RAM TIJDENS de handdruk, en daarom
 * weigert deze module te beginnen onder FWU_MIN_HEAP vrije heap.
 *
 * -------------------------------------------------------- niet blokkeren
 *
 * De mesh mag nooit op een netwerkverzoek wachten. Een TLS-handdruk is op dit
 * bord seconden werk en is met mbedtls niet in hapjes op te delen zoals
 * IpMonitor dat met ICMP en SNMP wel doet. Daarom staat het netwerkwerk hier
 * in een EIGEN FreeRTOS-taak die alleen bestaat zolang er werk is, en is
 * fwu_loop() zelf een toestandsmachine die nooit wacht: hij start de taak,
 * kijkt of ze klaar is, en handelt het resultaat af.
 *
 * Twee dingen gebeuren daarom met opzet NIET in die taak:
 *   - herstarten. De taak zet alleen een vlag; fwu_loop() vraagt de herstart
 *     aan langs dezelfde weg als /api/fw, zodat een antwoord nog weg kan.
 *   - naar de prefs schrijven. Dat gaat lui vanuit fwu_loop(), door
 *     brn_allow_write() heen, net als bij PacketFilter.
 *
 * Wat deze module NIET kan wegnemen: tijdens het SCHRIJVEN van ~1,4 MB naar
 * flash valt de instructiecache telkens kort uit, en dat merkt de LoRa-lus.
 * Dat is inherent aan elke OTA op dit bord en geldt net zo goed voor
 * /api/fw. Het duurt een minuut of twee, het gebeurt alleen op commando, en
 * het is de reden dat de controle (die niets naar flash schrijft) en de
 * installatie strikt gescheiden zijn.
 *
 * ---------------------------------------------------------- de weg terug
 *
 * WAT DEZE MODULE WEL VANGT: een beeld dat niet opstart. De vorige firmware
 * blijft in de andere sleuf staan (een OTA wist nooit de sleuf waar hij niet
 * in schrijft), en vlak voor de herstart schrijven we op WELKE versie daar
 * achterblijft -- zodat 'wifi fw rollback' over LoRa een versienummer kan
 * noemen in plaats van "iets".
 *
 * WAT DEZE MODULE NIET VANGT: een beeld dat wel opstart maar de wifi verkeerd
 * zet. Daar is langs deze weg niets aan te doen, en dat moet hier staan in
 * plaats van verzwegen worden. De enige echte vangnetten daarvoor liggen
 * elders en bestaan al: 'wifi fw rollback' over de mesh-CLI (LoRa staat er
 * voordat WiFi er is) en de veilige modus na herhaalde herstarts. Wat deze
 * module eraan bijdraagt is bescheiden maar niet niets:
 *   - ze weigert te installeren als de env-naam van het beeld niet die van
 *     deze node is, want dat is het beeld dat gegarandeerd verkeerd opstart;
 *   - ze weigert zonder sha256, zodat "half opgehaald" nooit "geboot" wordt;
 *   - ze noteert de achterblijvende versie, zodat de rollback te benoemen is.
 * ========================================================================= */

// --------------------------------------------------------------- grenzen

#define FWU_REPO_MAX      48    /* "eigenaar/naam" */
#define FWU_VER_MAX       24    /* "2.16.0", "v2.17.0-rc1" */
#define FWU_URL_MAX      192    /* browser_download_url van een asset */
#define FWU_ASSET_MAX     56    /* assetnaam */
#define FWU_SHA_HEX       64
#define FWU_MSG_MAX      100    /* laatste foutregel */

/* Standaardwaarden. Het interval is in UREN; 0 betekent "alleen op verzoek"
 * en is een geldige stand, geen uit-stand. */
#define FWU_DEF_REPO      "DinXke/MeshManagerNet"
#define FWU_DEF_INTERVAL  24

/* Pas controleren als de node een poos staat: vlak na een herstart is er van
 * alles aan de hand (wifi komt op, de mesh adverteert, de accu wordt gemeten)
 * en is een TLS-handdruk de slechtste extra belasting. */
#define FWU_BOOT_DELAY_MS (10UL * 60UL * 1000UL)

/* Onder deze vrije heap beginnen we niet aan een TLS-verbinding. mbedtls
 * vraagt bij de handdruk een in-buffer van 16 kB, een out-buffer en ruimte om
 * de keten te ontleden; krap beginnen levert geen nette fout op maar een
 * mislukte allocatie midden in een verbinding. Liever vooraf "te weinig
 * geheugen" zeggen. */
#define FWU_MIN_HEAP      60000

// ----------------------------------------------------------- toestanden

/* Waar de module nu staat. Loopt altijd via FWU_RUST terug. */
enum FwuFase {
  FWU_RUST = 0,      // niets te doen
  FWU_CONTROLE,      // de release wordt opgehaald
  FWU_OPHALEN,       // het beeld wordt opgehaald en geschreven
  FWU_GEREED         // klaar met schrijven, herstart staat gepland
};

/* Uitslag van de laatste controle. FWU_ONBEKEND is een echte derde toestand
 * en geen tussenstand: een repo zonder releases, een node zonder wifi en een
 * node die nog nooit gekeken heeft weten het alle drie NIET, en dat is iets
 * anders dan "je bent bij". Een leeg antwoord mag nooit als versie 0 gelezen
 * worden -- dan zou elke node zichzelf eeuwig als nieuwer dan niets zien. */
enum FwuUitslag {
  FWU_ONBEKEND = 0,
  FWU_BIJ,           // wat er staat is niet nieuwer dan wat hier draait
  FWU_NIEUWER,       // er staat een nieuwere versie klaar
  FWU_GEEN_RELEASE,  // de repo bestaat, maar heeft geen enkele release
  FWU_FOUT           // het is niet gelukt; zie fwu_last_error()
};

// -------------------------------------------------------------- de module

/* Leest /fwupd.json. Veilig vóór WiFi aan te roepen: zonder netwerk doet deze
 * module niets en meldt ze ook niets.
 *
 * `armed` false (veilige modus) laadt de instellingen maar laat de periodieke
 * controle UIT, zonder dat terug te schrijven -- zelfde afspraak als
 * pf_begin() en ipm_begin(). Een node die drie keer achter elkaar herstart
 * heeft, is een node waarvan de configuratie verdacht is; die hoort niet als
 * eerste daad een TLS-verbinding op te zetten. Installeren blijft wel mogelijk,
 * want dat is nu juist de reparatie. */
void fwu_begin(fs::FS& fs, bool armed = true);

/* Eén hap per ronde, blokkeert nooit. Start hoogstens een achtergrondtaak,
 * kijkt of er een klaar is, en schrijft lui de instellingen weg. */
void fwu_loop();

/* True zolang er een controle of een installatie loopt. Bedoeld voor de rem
 * van de brownout-module: zolang deze true is mag de node niet in slaap
 * vallen. Een node die halverwege het schrijven van een beeld gaat slapen, is
 * een node met een halve firmware in de passieve sleuf -- dat is op zich niet
 * fataal (er boot nog steeds het oude beeld), maar slapen tijdens een TLS-
 * verbinding kost wel de hele download. */
bool fwu_busy();

/* De hele 'fwcheck ...'-familie. `rest` is alles na het woord 'fwcheck'.
 * Geeft false als het commando niet begrepen werd, zodat de aanroeper kan
 * doorvallen.
 *
 * Eén parser voor de seriële CLI, de telnetconsole, de beheerpagina EN de
 * DM's over de mesh, om dezelfde reden als bij pf_command(): een tweede
 * implementatie is een tweede stel grenzen dat het op een dag oneens is met
 * dit stel.
 *
 * NIETS BLOKKEERT HIER. 'fwcheck nu' en 'fwcheck install ja' zetten het werk
 * in de wachtrij en antwoorden meteen; de uitslag staat even later in
 * 'fwcheck'. Bij een DM wacht de mesh op het antwoord, en een antwoord dat
 * dertig seconden op een TLS-handdruk wacht is een antwoord dat nooit komt.
 *
 *   fwcheck                 toestand in één regel
 *   fwcheck nu              nu controleren (achtergrond)
 *   fwcheck install         toont wat er geïnstalleerd zou worden -- doet niets
 *   fwcheck install ja      haalt het beeld op en schrijft het weg
 *   fwcheck interval <uur>  0 = alleen op verzoek
 *   fwcheck on | uit        periodieke controle aan/uit
 *   fwcheck repo <eig/naam> waar gekeken wordt
 *   fwcheck sha <hex>       sha256 met de hand opgeven voor de gevonden release
 *   fwcheck vergeet         de gevonden release wissen
 */
bool fwu_command(const char* rest, char* reply, size_t reply_max);

// --------------------------------------------------------------- uitlezen

bool        fwu_enabled();          // periodieke controle aan?
FwuFase     fwu_fase();
FwuUitslag  fwu_uitslag();
bool        fwu_update_available(); // er ligt een nieuwere versie klaar
const char* fwu_latest_version();   // "" als onbekend
const char* fwu_last_error();       // "" als er niets mis is
uint16_t    fwu_interval_h();

/* Eén Nederlandse regel voor de CLI-status, in de stijl van brn_status_nl(). */
void fwu_status_nl(char* uit, size_t max);

/* De velden voor de statistiek-JSON, zonder omsluitende accolades en zonder
 * komma ervoor of erna. Geeft het aantal geschreven tekens. Zelfde vorm als
 * brn_fill_json(). */
int fwu_fill_json(char* uit, size_t max);

/* Het volledige object voor een eigen tabblad / GET /api/fwcheck. Geeft het
 * aantal geschreven tekens, of 0 als het niet paste. */
size_t fwu_json(char* uit, size_t max);

// ------------------------------------------------------------------ haken

/* De twee haken naar MeshManagerNet.cpp. Ze zijn hier ZWAK gedefinieerd, met
 * een werkende terugval, zodat deze module ook compileert en werkt in een
 * boom waar die koppeling nog niet gelegd is. Zet er in MeshManagerNet.cpp een
 * gewone (sterke) definitie naast en die wint vanzelf bij het linken.
 *
 * Waarom haken en geen directe aanroep: fwNoteOther() en _reboot_pending zijn
 * statisch in MeshManagerNet.cpp en horen dat te blijven. Eén klein oppervlak
 * is beter dan dit bestand laten meekijken in andermans interne toestand. */

/* "In de sleuf waar we NIET uit draaien staat vanaf nu versie <ver>, en wij
 * draaien op dit moment uit <slot>." Wordt aangeroepen vlak voor de herstart
 * naar een vers geschreven beeld.
 *
 * Terugval schrijft hetzelfde /msfw.json dat MeshManagerNet leest, in exact
 * dezelfde vorm. Dat is met opzet een duplicaat en geen no-op: zonder deze
 * notitie kan 'wifi fw rollback' na een upgrade via deze weg niet zeggen
 * waarheen hij terugvalt, en dat is nu juist het commando dat een node op een
 * dak moet redden. Liever twee schrijvers van één klein bestand dan een
 * rollback die "onbekende versie" zegt. */
void fwu_host_note_other(const char* ver, const char* slot);

/* "Herstart over <ms> milliseconden." Terugval herstart zelf vanuit
 * fwu_loop(); de sterke versie in MeshManagerNet.cpp hoort _reboot_pending /
 * _reboot_at te zetten, zodat er maar één plek is die ESP.restart() doet. */
void fwu_host_schedule_reboot(uint32_t ms);
