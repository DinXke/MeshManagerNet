#pragma once

#include <Arduino.h>
#include <FS.h>

/* IpMonitor -- bewaking van gewone IP-apparaten vanaf deze repeater.
 *
 * WAT DIT NIET IS. MeshManager heeft al monitors, maar die pollen mesh-NODES
 * over LoRa: inloggen, uitvragen, telemetrie binnenhalen. Dit staat daar los
 * van en raakt de radio niet aan. Hier gaat het over het LAN waar de node
 * toevallig ook aan hangt -- de router, de switch, de NAS, de UPS -- en over
 * de twee vragen die je daar kan stellen zonder iets te installeren: "leef je
 * nog" (ICMP) en "wat is je waarde" (SNMP-GET op poort 161).
 *
 * WAAROM DIT OP DE REPEATER ZIT EN NIET OP EEN SERVER. Omdat de repeater al
 * op dat netwerk staat en het antwoord al naar de mesh kan brengen. Een
 * monitoringserver die zelf achter dezelfde stroomgroep hangt, meldt niets
 * meer op het moment dat het ertoe doet; deze node heeft een accu en een
 * zender. Dat is de hele reden.
 *
 * NIET-BLOKKEREND, EN DAT IS GEEN DETAIL. De LoRa-radio mag nooit wachten op
 * een ping of een SNMP-time-out. Daarom:
 *   - ICMP gaat via een EIGEN raw socket in non-blocking modus, niet via
 *     esp_ping(). Die laatste zet een FreeRTOS-taak op met callbacks uit een
 *     andere thread, en dan moet je sessies opruimen vanuit precies de taak
 *     die ze nog gebruikt. Hier gebeurt alles in de lus van de node: versturen
 *     is één sendto(), ophalen één recvfrom() die meteen terugkeert.
 *   - SNMP gaat over een gewone non-blocking UDP-socket, zelfde verhaal, en
 *     NIET via WiFiUDP: parsePacket() doet elke aanroep een malloc van 1460
 *     byte, en die zou hier elke lusronde opnieuw gebeuren zolang een antwoord
 *     uitblijft.
 *   - DNS gaat via tcpip_callback() + dns_gethostbyname() met een callback.
 *     WiFi.hostByName() blokkeert tot vijftien seconden; dat is drie minuten
 *     stilte per dag bij een hostnaam die niet meer bestaat.
 *   - Er loopt er altijd maar ÉÉN tegelijk. Eén toestandsmachine, één socket,
 *     één uitstaande vraag. Zestien monitors die samen zestien sockets open
 *     houden is zestien keer de kans op een vastloper, voor een lijst die je
 *     net zo goed na elkaar kan aflopen.
 *
 * WAT ER BEWUST NIET IN ZIT: SNMP-SET. Lezen kan niets kapotmaken; schrijven
 * wel, en dan vanaf een node op een dak zonder scherm.
 */

#define IPM_MAX          16     /* monitors; meer past niet in de reply-ruimte */
#define IPM_NAME_MAX     18
#define IPM_HOST_MAX     40     /* IP of hostnaam */
#define IPM_COMM_MAX     20     /* SNMP-community */
#define IPM_OID_MAX      40     /* OID in puntnotatie */
#define IPM_VALUE_MAX    40     /* laatste SNMP-waarde, als tekst */
#define IPM_CHAN_MAX     20     /* label van het meldkanaal */
#define IPM_PFX_MAX       6     /* bytes publieke sleutel van het meldcontact */
#define IPM_LIST_PAGE     6     /* monitors per pagina in 'ipmon list' */

/* Wat we vragen. Opgeslagen als getal in het JSON-bestand, dus de volgorde
 * ligt vast zodra er een node in het veld staat. */
enum IpmKind { IPM_PING = 0, IPM_SNMP = 1 };

/* De uitslag van de laatste ronde. IPM_ONBEKEND is geen tussenstand maar een
 * echte derde toestand: zolang er geen wifi is weten we het niet, en dan is
 * "weg" een leugen die een alarm zou opleveren voor elk apparaat tegelijk. */
enum IpmVerdict { IPM_ONBEKEND = 0, IPM_OP, IPM_WEG };

/* WAAR EEN MELDING HEEN GAAT. Twee wegen, los van elkaar aan en uit te zetten,
 * en per monitor te overrulen:
 *
 *   contact   een DM naar één contact uit de ACL van deze node. Komt aan met
 *             een ACK en paden, dus je weet dat het bezorgd is -- maar alleen
 *             bij die ene persoon.
 *   kanaal    een groepsbericht op een kanaal waarvan de sleutel bekend is
 *             (het publieke kanaal, een #hashtag-kanaal, of een sleutel die je
 *             zelf uitdeelt). Iedereen die dat kanaal volgt leest mee, maar er
 *             is GEEN ACK: een kanaalbericht is één flood en verder niets. Wie
 *             zeker wil weten dat de melding aankwam, heeft het contact nodig.
 *
 * Allebei tegelijk mag, en dat is voor een dakrepeater de verstandige stand:
 * het kanaal voor de observers, de DM voor wie de ladder moet halen.
 *
 * Een kanaalbericht van een repeater is geen tegenspraak met "een repeater kan
 * een kanaal niet lezen". Lezen vraagt de sleutel, zenden ook -- en deze node
 * kent precies die ene sleutel die iemand er bewust in heeft gezet. Zie
 * MyMesh::sendChannelText(). */
#define IPM_DST_GLOBAAL   0     /* per monitor: volg de globale instelling */
#define IPM_DST_CONTACT   1
#define IPM_DST_KANAAL    2
#define IPM_DST_BEIDE     3
/* Alleen per monitor: wel bewaken, nergens over melden. Niet met de drie
 * vlaggen hierboven uit te drukken -- 0 betekent daar al "volg het globale" --
 * dus een eigen waarde. Een apparaat dat je in 'ipmon' wil zien zonder dat er
 * iemand voor gewekt wordt, is een echte wens en geen randgeval. */
#define IPM_DST_NERGENS   4

/* De twee verzendhaken. Zelfde patroon als BrownOut.h: deze module blijft
 * bordonafhankelijk en weet niets van een MyMesh, een ACL of een pakketpool.
 * Blijven ze NULL, dan werkt de bewaking gewoon en gaat de melding alleen naar
 * Serial -- geen stille crash, wel zichtbaar in 'ipmon'.
 *
 *   dm    pfx/plen = de eerste bytes van de publieke sleutel van het contact,
 *         precies wat MyMesh::ohSendAlert() verwacht.
 *   chan  secret/secret_len = de kanaalsleutel (16 of 32 byte), zoals
 *         MyMesh::sendChannelText() hem wil.
 *
 * Beide geven false als het niet gelukt is; de module telt dat en zet het in
 * de status, zodat "de melding is nergens heen gegaan" zichtbaar is. */
typedef bool (*IpmDmFn)(const uint8_t* pfx, int plen, const char* tekst);
typedef bool (*IpmChanFn)(const uint8_t* secret, int secret_len, const char* tekst);
void ipm_set_senders(IpmDmFn dm, IpmChanFn chan);

/* Een DERDE, optionele weg naar buiten voor wie er al een heeft -- de MQTT-
 * publicatie bijvoorbeeld. Wordt naast de twee hierboven aangeroepen, niet in
 * plaats daarvan.
 *
 * `hersteld` false = het apparaat is weg, true = het is terug. Eén functie voor
 * beide, want een herstelmelding zonder de storing ervoor is nutteloos en ze
 * horen dus langs dezelfde weg te gaan. `tekst` is al kort genoeg voor een DM
 * (< 100 tekens) en bevat geen regeleindes of aanhalingstekens. */
typedef void (*IpmAlertFn)(const char* naam, const char* host, bool hersteld, const char* tekst);
void ipm_set_alert_cb(IpmAlertFn fn);

/* Leest /ipmon.json. Veilig vóór WiFi aan te roepen: zonder netwerk doet de
 * module niets en telt ze ook niets als storing.
 *
 * `armed` false (veilige modus) laadt de monitors maar laat de bewaking UIT,
 * zonder dat terug te schrijven -- zelfde afspraak als pf_begin(). Een node die
 * drie keer achter elkaar herstart heeft, moet eerst bewijzen dat hij blijft
 * staan voordat hij alarmen de wereld in stuurt. */
void ipm_begin(fs::FS& fs, bool armed = true);

/* Eén hap per ronde, blokkeert nooit. Doet hoogstens: één socketoproep, één
 * vergelijking per monitor, en eens in de zoveel tijd een schrijfactie naar
 * flash (en die alleen als brn_allow_write() het toestaat). */
void ipm_loop();

/* De hele 'ipmon ...'-familie. `rest` is alles na het woord 'ipmon'. Geeft
 * false als het commando niet begrepen werd, zodat de aanroeper kan doorvallen.
 *
 * Eén parser voor de seriële CLI, de telnetconsole, de beheerpagina EN de
 * DM's over de mesh, om dezelfde reden als bij pf_command(): een tweede
 * implementatie is een tweede stel grenzen dat het op een dag oneens is met
 * dit stel. Via mmnet_handle_command() komt dit vanzelf in alle vier terecht --
 * MyMesh::handleCommand() is voor een DM van een admin-contact precies dezelfde
 * ingang als voor een getypte regel.
 *
 * TWEE DINGEN DIE DAARUIT VOLGEN, en ze staan hier omdat ze de vorm van de
 * code bepalen:
 *
 *   NIETS MAG BLOKKEREN. Bij de telnetconsole zit er een mens achter die wacht;
 *   bij een DM wacht de mesh. 'ipmon test' meet dus NIET ter plekke maar zet de
 *   monitor vooraan de rij en antwoordt meteen; de uitslag staat een paar
 *   seconden later in 'ipmon <naam>'. Een schrijfactie naar flash gebeurt hier
 *   ook nooit -- die wordt alleen gemarkeerd en volgt later uit ipm_loop().
 *
 *   HET ANTWOORD MOET IN EEN PAKKET PASSEN. Een DM-antwoord is ~155 tekens.
 *   'ipmon list' geeft daarom pagina's van IPM_LIST_PAGE stuks met de volle
 *   tabel naar Serial, en zegt erbij hoeveel er nog volgt. Een lijst die
 *   stilletjes afkapt is erger dan een korte lijst. */
bool ipm_command(const char* rest, char* reply, size_t reply_max);

/* Uitlezen, voor de statusregel en de JSON van de site. */
bool ipm_enabled();
int  ipm_count();        /* ingestelde monitors */
int  ipm_down_count();   /* monitors die nu boven de drempel zitten */

/* Eén Nederlandse regel voor de CLI-status, in de stijl van brn_status_nl(). */
void ipm_status_nl(char* uit, size_t max);

/* De toestand als JSON voor de site/MQTT. `detail` zet er de monitors zelf bij;
 * zonder detail is het één handvol getallen. Zelfde afweging als bij
 * pf_summary_json(): de korte versie mag in elk bericht mee, de lange hoort
 * achter een vraag van iemand die ernaar kijkt. Geeft het aantal geschreven
 * tekens, of 0 als het niet paste. */
size_t ipm_summary_json(char* out, size_t max, bool detail = false);

/* ---------------------------------------------------------------------------
 * Toegangshaken voor WifiAuto (energiemodus 'netuitval'), sinds 2.18.0.
 *
 * Puur lezen, op een na: ipm_measure_now() doet wat 'ipmon test' doet, zonder
 * de rest van die commandoparser. Er verandert niets aan de bewaking zelf.
 *
 * WAAROM ER EEN 'metingen'-TELLER IS. De uitslag van een monitor blijft staan
 * als er geen wifi is (ipm_loop() telt dan niets), dus een uitslag zegt niets
 * over NU. WifiAuto onthoudt de teller op het moment dat wifi terugkwam en
 * vertrouwt een uitslag pas als de teller daarna gestegen is. */
struct IpmInfo {
  char     naam[IPM_NAME_MAX];
  bool     aan;         /* de monitor zelf staat aan */
  bool     bezig;       /* er loopt nu een meting van deze monitor */
  uint8_t  uitslag;     /* IpmVerdict */
  uint16_t fouten;      /* opeenvolgende mislukkingen, 0 na een geslaagde meting */
  uint16_t interval;    /* seconden */
  uint32_t metingen;    /* afgeronde metingen (goed + fout) sinds de start */
};

/* Vult `uit` voor monitor i (0-gebaseerd). False als i buiten de lijst valt. */
bool ipm_info(int i, IpmInfo* uit);

/* Zoekt een monitor op exacte naam (hoofdletterongevoelig). -1 = niet gevonden.
 * Bewust GEEN volgnummer zoals monVind(): een volgnummer schuift op als er een
 * monitor tussenuit gaat, en dan wijst een bewaarde keuze naar de verkeerde. */
int ipm_find_name(const char* naam);

/* Zet monitor i vooraan de rij voor de volgende ronde, zonder de DNS-cache te
 * wissen. Doet niets zolang er geen wifi is of de bewaking uitstaat; de
 * meting zelf gebeurt in ipm_loop(). */
void ipm_measure_now(int i);

/* True zolang er een alarm- of herstelmelding klaarstaat die ipm_loop() nog
 * moet versturen, EN ipm_loop() ze kan versturen (wifi aan en gezet). Een melding
 * die niet weg kan omdat er geen wifi is, telt niet: erop wachten helpt niet. */
bool ipm_alert_pending();

/* Het antwoord van GET /api/ipmon: het globale deel van ipm_summary_json()
 * (zelfde velden, ongewijzigd) plus per monitor ALLES wat een bewerkscherm
 * nodig heeft: volgnummer, bestemming (d), of er een SNMP-community is
 * ingesteld (cs), de OID en de versie.
 *
 * DE COMMUNITY KOMT NOOIT TERUG. Het is een wachtwoord in klare tekst op een
 * node achter Basic-auth; je kunt hem schrijven ('ipmon snmp ...') maar niet
 * lezen -- alleen 'ingesteld ja/nee'. Alle tekst loopt door `esc` (jsonEsc()).
 * Past een monitor niet meer, dan wordt er op een heel element afgekapt en
 * staat er "trunc":1. Geeft het aantal tekens, 0 als zelfs het begin niet past. */
typedef void (*IpmEscFn)(char* dest, size_t max, const char* src);
size_t ipm_edit_json(char* out, size_t max, IpmEscFn esc);

/* ipm_command() voor de webserver (POST /api/ipmon). Hetzelfde commando, met een
 * uitzondering: 'proef' stuurt een echt bericht de lucht in, en dat hoort niet
 * te gebeuren op de taak van de webserver (de mesh-code is daar niet voor
 * gemaakt). Die wordt dus in de wachtrij gezet en vertrekt vanuit ipm_loop();
 * het antwoord zegt dat eerlijk, en de uitslag staat daarna in de meldingenlijst
 * (AlertLog). Al het andere gaat meteen door ipm_command() en schrijft nooit
 * zelf naar flash. */
bool ipm_command_web(const char* rest, char* reply, size_t reply_max);

/* ---------------------------------------------------------------------------
 * Niet-blokkerende DNS voor andere modules (NTP), op dezelfde weg als de
 * monitors: dns_gethostbyname() IN de tcpip-thread via tcpip_try_callback() en
 * een callback. Geen WiFi.hostByName(), dat tot vijftien seconden blokkeert.
 *
 * De monitors zelf gebruiken een enkele set variabelen, omdat IpMonitor er maar
 * een opzoeking tegelijk heeft. Een tweede gebruiker daarnaast zou die delen en
 * de uitslagen door elkaar halen, dus er zijn hier aparte PLEKKEN (slots), elk
 * met een eigen toestand. Een opzoeking die we opgeven (time-out) kan niet
 * geannuleerd worden: de callback komt later alsnog. Daarom heeft een plek een
 * toestand 'verlaten': komt de callback daarna, dan maakt HIJ de plek vrij, en
 * schrijft hij niet in iets dat al voor een volgende opzoeking is hergebruikt.
 *
 *   ipm_dns_start()  geeft een plek (>= 0) of -1 als er geen is (of de
 *                    tcpip-wachtrij vol zit); de naam moet een HOSTNAAM zijn --
 *                    een IP-adres hoort de aanroeper zelf te herkennen.
 *   ipm_dns_poll()   0 = loopt nog, 1 = klaar (*ip = IPv4 in netwerkvolgorde,
 *                    0 = bestaat niet; de plek is dan weer vrij), -1 = plek onbekend
 *   ipm_dns_cancel() geef het op; de plek komt vanzelf vrij */
int  ipm_dns_start(const char* naam);
int  ipm_dns_poll(int plek, uint32_t* ip);
void ipm_dns_cancel(int plek);
