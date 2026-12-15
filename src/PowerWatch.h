#pragma once

#include <Arduino.h>
#include <FS.h>

class MyMesh;

/* ============================================================================
 * PowerWatch -- merken dat deze node niet meer geladen wordt, en dat over de
 * mesh melden voordat de accu op is.
 *
 * DE OPSTELLING. Deze dakrepeater hangt aan een vaste USB-voeding van het
 * stroomnet, op de solar-ingang, met een powerbank van 10.000 mAh als buffer.
 * Valt het net weg, dan loopt hij door op de buffer en merkt niemand iets --
 * tot de buffer leeg is en de node van het dak af moet. Precies dat gat vult
 * deze module: een melding op het moment dat het misgaat, niet uren later.
 *
 * WAT DIT BORD KAN METEN, EN WAT NIET. Er is EEN meetpunt: PIN_VBAT_READ
 * (GPIO 1, via PIN_ADC_CTRL 37), uitgelezen door ESP32Board::getBattMilliVolts().
 * Dat is de klemspanning, en meer is er niet. Er is geen aparte meting van de
 * solar-ingang, geen laadstroom, geen stand van de powerbank.
 *
 * Daaruit volgt rechtstreeks wat deze module NIET kan, en dat staat hier
 * zodat niemand het later alsnog in de statusregel verzint:
 *
 *   - Hij kan niet zien WELKE ingang wegviel. Net weg en powerbank leeg zien
 *     er aan de ADC hetzelfde uit: de spanning begint te zakken. De melding
 *     zegt daarom "geen lading meer", niet "het net is weg".
 *   - Hij kan niet zien of er stroom BIJ komt zolang de spanning stil staat.
 *     Een vol systeem aan de lader en een vol systeem zonder lader geven
 *     dezelfde meting. Pas als de spanning gaat zakken is er iets te zeggen.
 *   - Hij kan geen resterende looptijd schatten. Zie "GEEN LOOPTIJD" onderaan.
 *
 * ------------------------------------------------------------------- de les
 *
 * WAAROM ER GEEN VASTE DREMPEL IN mV STAAT. In een zusterproject stonden de
 * drempels op 4,09 en 4,12 V -- zo dicht bij de werkelijke laadspanning dat de
 * detectie maandenlang nooit is aangeslagen, zonder dat iemand dat zag. Een
 * drempel die je vooraf verzint, moet je vooraf goed verzinnen, en dat kan
 * niet: de laadspanning van deze opstelling kent alleen deze node.
 *
 * Daarom meet PowerWatch RELATIEF. Hij leert zelf de rustspanning terwijl er
 * geladen wordt (de referentie, een hoogwatermerk) en slaat aan zodra de
 * werkspanning PW_DEF_DROP_MV onder die referentie zakt en daar blijft. Die
 * detectie kan niet stilletjes nooit aanslaan: elke echte ontlading passeert
 * vroeg of laat 60 mV onder de hoogste waarde die hij ooit gemeten heeft. Ze
 * kan hoogstens LAAT aanslaan (bij een trage ontlading), en dat is zichtbaar
 * in plaats van stil.
 *
 * Verder, tegen precies dezelfde fout:
 *   - De drempels zijn instelbaar over de mesh-CLI ('power val/terug/min').
 *   - Bij het opstarten logt de node wat hij MEET: spanning, referentie, en de
 *     spanning waaronder het alarm afgaat. Kalibreren hoeft dus niet te
 *     beginnen met gokken.
 *   - 'power verloop' geeft zes uur gemeten spanning terug over de CLI, zodat
 *     de werkelijke laadspanning af te lezen is in plaats van aan te nemen.
 *   - De absolute drempel ('power min') staat standaard UIT. Een absolute
 *     standaardwaarde is nu juist de val waar het zusterproject in liep.
 *
 * ---------------------------------------------------- waarlangs het alarm gaat
 *
 * ALLEEN OVER LORA, EN DAAR IS MAAR EEN REDEN VOOR. Bij een netstoring valt
 * alles tegelijk weg: de router, de switch, de wifi, de openHop-server en de
 * MQTT-broker. Een melding langs een van die wegen is een melding die precies
 * dan niet aankomt. De mesh daarentegen draait op accu's en blijft staan.
 *
 * Dus: geen MQTT, geen HTTP, geen socket, niets dat op een netwerk wacht of
 * erop kan vastlopen. De verzendweg hieronder raakt alleen de radio --
 * createDatagram()/createGroupDatagram() plus sendDirect()/sendFloodScoped(),
 * die het pakket in de zendwachtrij van de Dispatcher leggen en meteen
 * terugkeren. Er is geen aanroep in dit bestand die kan blokkeren.
 *
 * TWEE SOORTEN BESTEMMING, en ze vullen elkaar aan:
 *
 *   contacten  Tot PW_DEST_MAX_N sleutelprefixen van contacten die op deze
 *              node inloggen. Een DM is gericht en wordt door de ontvanger
 *              bevestigd. Meerdere en niet een, want bij een stroomstoring kan
 *              de ONTVANGER net zo goed weg zijn.
 *   kanaal     Een groepsbericht. Iedereen die het kanaal heeft leest mee, ook
 *              wie pas later aanzet. Bedoeld voor een kanaal met een algemeen
 *              bekende sleutel of een hashtag-kanaal: dan hoeft er niemand
 *              vooraf te worden toegevoegd en kunnen observers meekijken. Een
 *              kanaalbericht wordt NIET bevestigd -- daarom is het een
 *              aanvulling op de DM's en geen vervanging.
 *
 * Beide staan standaard uit. Een node die ongevraagd gaat zenden is erger dan
 * een node die zwijgt.
 *
 * ------------------------------------------------- hoe dit zich tot BrownOut
 * verhoudt
 *
 * BrownOut en PowerWatch kijken naar dezelfde spanning en doen iets anders;
 * ze mogen elkaar niet in de weg zitten. De afspraak:
 *
 *   - EEN METING. PowerWatch meet NIET zelf. Hij leest brn_mv(): de mediaan
 *     over acht metingen die BrownOut toch al doet, waar een zendpiek al uit
 *     gegooid is. Twee meetringen zouden twee waarheden over een ADC geven.
 *   - BrownOut beslist, PowerWatch meldt. PowerWatch legt de node nooit slapen,
 *     blokkeert nooit een schrijfactie en zet brn_set_inhibit() niet.
 *   - PowerWatch slaat eerder aan, en dat is de bedoeling. 60 mV onder de
 *     referentie is op deze opstelling een kwestie van minuten tot uren na het
 *     wegvallen; BrownOut komt pas in actie onder 15 % (schrijven) en 10 %
 *     (slapen), uren later. De melding gaat dus de lucht in terwijl de node nog
 *     ruim in de lucht is.
 *   - Geen tegenspraak. Zolang brn_charging() zegt dat er stroom bij komt,
 *     meldt PowerWatch niets -- dat is de module die de laaddetectie al heeft,
 *     en een tweede mening is hier een tweede bug.
 *   - De configuratie gaat door brn_allow_write(). Staat de accu laag, dan
 *     schrijft PowerWatch niet naar SPIFFS; de instelling blijft wel werken
 *     tot de volgende herstart.
 *   - Legt BrownOut de node toch slapen, dan stopt PowerWatch mee. De toestand
 *     gaat in RTC-geheugen mee door de deep sleep, zodat de node na het wakker
 *     worden niet opnieuw hetzelfde alarm stuurt.
 *
 * ------------------------------------------------------- GEEN LOOPTIJD
 *
 * Een schatting van de resterende looptijd zit hier BEWUST NIET in, en dat is
 * geen vergeten werk:
 *
 *   1. De buffer is een powerbank met een geregelde 5 V-uitgang. Die houdt de
 *      gemeten spanning vlak tot hij afslaat. Een vlakke spanning draagt geen
 *      informatie over wat er nog in zit; elke "nog x uur" zou een getal zijn
 *      uit een capaciteit die deze node niet kan meten.
 *   2. Ook op het kale celpad ligt 80 % van de capaciteit tussen 4200 en
 *      3700 mV, dat is ~50 mV per 10 %, tegenover ~5 mV ADC-ruis plus de
 *      zakking tijdens zenden. Het verloop over minuten verdrinkt daarin.
 *   3. Met een meetpunt is niet te zien of de buffer meelevert of bijlaadt,
 *      dus ook niet welk deel van de daling van welke bron komt.
 *
 * Wat er WEL is, is het gemeten verloop in mV per uur (pw_slope_mv_h()). Dat is
 * een meting en geen voorspelling, het staat als zodanig in de status, en wie
 * wil extrapoleren heeft het getal. Een label "nog 7 uur" dat er twee kan zijn,
 * is erger dan geen label.
 * ==========================================================================*/

// ------------------------------------------------------------------- toestand

enum PwState {
  PW_WARMUP = 0,   // nog geen oordeel: te kort op, of geen bruikbare meting
  PW_NET,          // er wordt geladen, of de spanning staat stil op de referentie
  PW_BATT          // geen lading meer; de node loopt op de buffer
};

/* Na de mesh en na brn_begin() aanroepen -- PowerWatch leest de meetwaarde van
 * BrownOut, dus die moet al gevuld zijn. `mesh` mag NULL zijn: dan werkt alles
 * behalve het versturen van de melding. */
void pw_begin(fs::FS& fs, MyMesh* mesh);

/* Uit de hoofdlus. Kijkt hoogstens eens per PW_SAMPLE_MS en blokkeert nooit. */
void pw_loop();

// ------------------------------------------------------------------ uitlezen

PwState  pw_state();
bool     pw_enabled();
uint16_t pw_mv();           // werkspanning (mediaan van BrownOut), 0 = onbekend
uint16_t pw_ref_mv();       // geleerde referentie, 0 = nog niet geleerd
uint16_t pw_trigger_mv();   // onder deze spanning slaat het alarm aan, 0 = n.v.t.
int16_t  pw_slope_mv_h();   // gemeten verloop in mV per uur; negatief = zakt
uint32_t pw_since_s();      // seconden in de huidige toestand
uint32_t pw_events();       // aantal keren dat de voeding wegviel sinds boot

// -------------------------------------------------------------------- uitvoer

/* Eén Nederlandse regel voor de CLI-status en de beheerpagina. */
void pw_status_nl(char* uit, size_t max);

/* De velden voor de statistiek-JSON, zonder omsluitende accolades en zonder
 * komma ervoor of erna. Geeft het aantal geschreven tekens, 0 als het niet
 * paste. Zelfde vorm als brn_fill_json(). */
int pw_fill_json(char* uit, size_t max);

/* De CLI: 'power', 'power on|uit', 'power naar <hex[,hex...]|uit>',
 * 'power kanaal <#naam|hex32|publiek|uit>', 'power val <mV>',
 * 'power terug <mV>', 'power min <mV|uit>', 'power helling <mV/u|uit>',
 * 'power hold <min>', 'power herhaal <n>', 'power ijk', 'power verloop',
 * 'power test', 'power nu'.
 *
 * Geeft false als het commando niet voor ons is, zodat de aanroeper kan
 * doorvallen -- 'poweroff' en 'powersaving' uit de standaard-CLI blijven dus
 * gewoon werken. */
bool pw_handle_command(const char* cmd, char* reply, size_t reply_max);

/* Het antwoord van GET /api/pw: de velden van pw_fill_json() (ongewijzigd, als
 * "pw":{...}) plus de bestemmingen, het kanaal en de kwartierwaarden. Tekst
 * loopt door `esc` (jsonEsc()). Geeft het aantal tekens, 0 als het niet paste. */
typedef void (*PwEscFn)(char* dest, size_t max, const char* src);
size_t pw_detail_json(char* out, size_t max, PwEscFn esc);

/* pw_handle_command() voor de webserver (POST /api/pw); `arg` is alles NA het
 * woord 'power'. Twee verschillen met de gewone aanroep, allebei omdat de
 * webserver op een eigen taak draait:
 *   - een instelling wordt niet op die taak naar flash geschreven maar gemarkeerd
 *     en door pw_loop() weggeschreven (dezelfde brn_allow_write()-poort);
 *   - 'test' (een echt bericht de lucht in) gaat in de wachtrij en vertrekt uit
 *     pw_loop(). Het antwoord zegt dat; de uitslag staat in de meldingenlijst. */
bool pw_command_web(const char* arg, char* reply, size_t reply_max);
