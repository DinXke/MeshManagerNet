#include "PowerWatch.h"

#include "BrownOut.h"
#include "AlertLog.h"
#include "MyMesh.h"

#include <Utils.h>
#include <string.h>
#include <stdlib.h>

#if defined(ESP32)
  #include <esp_attr.h>
#endif

// ------------------------------------------------------------- instellingen

/* Eigen bestand. /mspwr.json is al bezet door de zendvermogensregels in
 * MeshManagerNet (MMPWR_FILE); dit is iets anders en hoort niet in hetzelfde
 * bestand te landen. */
#define PW_CFG_FILE      "/mmvoed.json"

/* Hoe vaak we kijken. We METEN hier niet: brn_mv() is de mediaan over acht
 * metingen die BrownOut toch al elke tien seconden doet, met de zendpieken er
 * al uit. Eens per halve minuut kijken is dus gratis en levert een waarde die
 * al over tachtig seconden is gladgestreken. */
#define PW_SAMPLE_MS     30000UL

/* De geschiedenis voor 'power verloop': zes uur, in stappen van een kwartier.
 * 24 * 2 bytes. Dit is het kalibratiegereedschap uit de kop van PowerWatch.h:
 * hiermee lees je de werkelijke laadspanning van DEZE opstelling af in plaats
 * van hem te verzinnen. */
#define PW_HIST_MS       900000UL
#define PW_HIST_N        24

/* Zoveel na het opstarten (of na het wakker worden) gebeurt er niets: geen
 * toestandswissel en geen melding. De node heeft dan WiFi, MQTT en de radio
 * aangezet, en dat zijn precies de pieken die je niet als "voeding weg" wilt
 * lezen. De referentie wordt in die tijd wel al geleerd. */
#define PW_WARMUP_MS     600000UL

/* Herhaling van een melding die al verstuurd is. Een DM wordt door de
 * ontvanger wel bevestigd, maar de verzendweg hieronder ziet die ACK niet, en
 * een kanaalbericht wordt helemaal niet bevestigd. Een enkel verloren pakket
 * zou dus betekenen dat er geen waarschuwing was. Hoogstens 1 + 'herhaal'
 * berichten per gebeurtenis; daarna stil tot de toestand wisselt. */
#define PW_REPEAT_MS     900000UL

/* Dezelfde rem, dezelfde waarde en dezelfde reden als MON_ALERT_DEDUP_MS in
 * MeshManagerNet.cpp (zie het blok 'alerts' daar): twee toestandswissels kort
 * na elkaar -- spanning die op een drempel hangt -- mogen geen reeks berichten
 * opleveren. Daar remt hij alerts die BINNENKOMEN van een gemonitorde node,
 * hier alerts die deze node ZELF stuurt; het zijn twee kanten van dezelfde
 * radio en dus van hetzelfde budget. */
#define PW_MELD_DEDUP_MS 60000UL

/* De bestemmingen. Een sleutelprefix heeft dezelfde vorm en hetzelfde maximum
 * als 'openhop melding', met opzet -- het is dezelfde soort instelling en twee
 * spellingen voor hetzelfde is er een te veel om uit te leggen.
 *
 * VIER contacten en niet een: bij een netstoring kan de ontvanger net zo goed
 * weg zijn. Vier is ruim genoeg voor de mensen die zo'n node beheren en kost
 * vier korte DM's aan zendtijd, eens per storing. */
#define PW_DEST_MAX      8      // bytes per sleutelprefix
#define PW_DEST_MAX_N    4      // aantal contacten
#define PW_CHAN_KEY      16     // kanaalsleutel: 128 bits, zoals MeshCore ze doet
#define PW_CHAN_LABEL    20

/* De algemeen bekende sleutel van het publieke kanaal, zoals in
 * docs/companion_protocol.md ("Public Channel"). Letterlijk publiek: hij staat
 * in de documentatie en in elke client. Dat is hier geen bezwaar maar de
 * bedoeling -- een stroomstoringsmelding is geen geheim en moet juist door
 * willekeurige luisteraars te lezen zijn. */
static const uint8_t PW_PUBLIC_KEY[PW_CHAN_KEY] = {
  0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a,
  0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72
};

/* De langste tekst die in een groepsbericht past. createGroupDatagram()
 * weigert boven MAX_PACKET_PAYLOAD - 1 - (CIPHER_BLOCK_SIZE-1) = 168 bytes
 * nuttige lading, waarvan 5 naar tijdstempel en soort gaan. 150 laat marge en
 * is ruim voor "naam: tekst". */
#define PW_TEXT_MAX      150

/* Per bord te overschrijven met een -D in platformio.ini. De verantwoording
 * van elke waarde staat bij de CLI-hulptekst en in PowerWatch.h.
 *
 *   val    60 mV  zoveel onder de geleerde referentie heet "laadt niet meer".
 *                 De mediaan van BrownOut heeft ~5 mV ruis, dus dit is ruim
 *                 twaalf keer de ruis, en het is GEEN absolute waarde: elke
 *                 echte ontlading passeert vroeg of laat 60 mV onder de
 *                 hoogste waarde die deze node ooit heeft gemeten. Daarmee
 *                 kan deze detectie wel LAAT aanslaan, maar niet stilletjes
 *                 nooit -- precies de fout van het zusterproject.
 *   terug  40 mV  zoveel boven het laagste punt van deze storing heet "weer
 *                 lading". Lager dan 'val', want een lader die net begint tilt
 *                 de klemspanning minder op dan een ontlading hem laat zakken.
 *   min     0 mV  absolute ondergrens, standaard UIT. Bewust uit: een absolute
 *                 standaardwaarde is nu juist de val waar het zusterproject in
 *                 liep. Wie na 'power verloop' weet waar zijn opstelling zit,
 *                 mag hem zetten.
 *   helling 0     daling in mV per uur die op zichzelf al alarm geeft, ook
 *                 standaard UIT. Zie de uitleg bij 'power helling': dit is de
 *                 knop voor wie EERDER gewaarschuwd wil worden dan de 60 mV,
 *                 met het bijbehorende risico op vals alarm.
 *   hold    5 min zoveel aaneengesloten metingen voordat de toestand wisselt.
 *                 Tien metingen van een mediaan over acht; een zendpiek of een
 *                 enkele slechte ADC-uitlezing haalt dat niet.
 *   herhaal 2     hoogstens twee herhalingen van dezelfde melding.
 */
#ifndef PW_DEF_DROP_MV
  #define PW_DEF_DROP_MV    60
#endif
#ifndef PW_DEF_RISE_MV
  #define PW_DEF_RISE_MV    40
#endif
#ifndef PW_DEF_MIN_MV
  #define PW_DEF_MIN_MV      0
#endif
#ifndef PW_DEF_SLOPE
  #define PW_DEF_SLOPE       0
#endif
#ifndef PW_DEF_HOLD_MIN
  #define PW_DEF_HOLD_MIN    5
#endif
#ifndef PW_DEF_REPEAT
  #define PW_DEF_REPEAT      2
#endif

static bool     _on       = true;
static uint16_t _drop_mv  = PW_DEF_DROP_MV;
static uint16_t _rise_mv  = PW_DEF_RISE_MV;
static uint16_t _min_mv   = PW_DEF_MIN_MV;
static uint16_t _slope_lim = PW_DEF_SLOPE;    // mV per uur, als positief getal
static uint16_t _hold_min = PW_DEF_HOLD_MIN;
static uint8_t  _repeat   = PW_DEF_REPEAT;

static uint8_t  _dest[PW_DEST_MAX_N][PW_DEST_MAX];
static uint8_t  _dest_len[PW_DEST_MAX_N];
static uint8_t  _dest_n   = 0;

static bool     _chan_on  = false;
static uint8_t  _chan_key[PW_CHAN_KEY];
static char     _chan_label[PW_CHAN_LABEL];

// ---------------------------------------------------------------- toestand

static fs::FS* _fs   = NULL;
static MyMesh* _mesh = NULL;

static PwState  _state     = PW_WARMUP;
static uint16_t _mv        = 0;      // werkwaarde, van brn_mv()
static uint16_t _ref_mv    = 0;      // hoogwatermerk terwijl er geladen wordt
static uint16_t _low_mv    = 0;      // laagwatermerk tijdens deze storing
static uint16_t _hold      = 0;      // aaneengesloten metingen die wijzen op een wissel
static uint32_t _events    = 0;      // hoe vaak de voeding wegviel sinds boot
static const char* _reden  = "";     // welke drempel het laatst aansloeg

static unsigned long _next_sample = 0;
static unsigned long _arm_at      = 0;   // voor dit moment: geen wissel, geen melding
static unsigned long _state_since = 0;
static unsigned long _last_meld   = 0;
static unsigned long _next_repeat = 0;
static uint8_t       _meld_done   = 0;   // GESLAAGDE meldingen voor deze gebeurtenis
static uint32_t      _meld_dm     = 0;
static uint32_t      _meld_ch     = 0;
static uint32_t      _meld_fail   = 0;

static uint16_t _hist[PW_HIST_N];
static uint8_t  _hist_n = 0;
static uint8_t  _hist_i = 0;
static unsigned long _hist_at = 0;

static bool _dirty = false;          // instelling nog niet naar flash geschreven

/* EEN MELDING DIE NOG MOET. Zonder dit zou een alarm dat op het moment zelf
 * niet weg kon -- de pakketpool was even leeg, of de rem hierboven stond nog
 * open van een 'power test' een halve minuut eerder -- stilletjes verdwijnen.
 * Precies de stille mislukking die deze hele module moet voorkomen. Dus wordt
 * de tekst vastgehouden en elke ronde opnieuw aangeboden tot hij vertrekt.
 *
 * De tekst is die van het MOMENT VAN DETECTIE en wordt niet bijgewerkt: bij
 * een melding die tien minuten later alsnog vertrekt, wil je lezen wat de node
 * zag toen hij het merkte, niet wat er inmiddels van over is. */
#define PW_PENDING_TRIES  20         // 20 x 30 s = tien minuten proberen
static bool     _pending = false;
static char     _pending_tekst[PW_TEXT_MAX];
static uint8_t  _pending_tries = 0;

/* Overleeft de deep sleep van BrownOut. Net als daar overleeft RTC-geheugen op
 * ESP32 OOK een gewone ESP.restart(), en hier is dat precies goed: een node die
 * herstart terwijl de voeding weg is, moet niet opnieuw hetzelfde alarm sturen.
 * Een ECHTE spanningsval wist dit geheugen wel, en dan beginnen we schoon --
 * wat ook klopt, want dan is de referentie van voor de val niets meer waard. */
#if defined(ESP32)
RTC_DATA_ATTR static uint32_t _rtc_magic = 0;
RTC_DATA_ATTR static uint8_t  _rtc_state = 0;
RTC_DATA_ATTR static uint16_t _rtc_ref   = 0;
RTC_DATA_ATTR static uint16_t _rtc_low   = 0;
RTC_DATA_ATTR static uint8_t  _rtc_meld  = 0;
#define PW_RTC_MAGIC  0x50575431UL     // "PWT1"
#endif

static bool passedMs(unsigned long t) { return (long)(millis() - t) >= 0; }

static uint16_t holdSamples() {
  unsigned long n = ((unsigned long)_hold_min * 60000UL) / PW_SAMPLE_MS;
  if (n < 1) n = 1;
  return (uint16_t)n;
}

// ------------------------------------------------------ bestemmingen lezen

static int hexByte(const char* p) {
  int v = 0;
  for (int i = 0; i < 2; i++) {
    char c = p[i];
    if (c >= '0' && c <= '9') v = (v << 4) | (c - '0');
    else if (c >= 'a' && c <= 'f') v = (v << 4) | (c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v = (v << 4) | (c - 'A' + 10);
    else return -1;
  }
  return v;
}

/* Eén prefix uit hex. Geeft 0 bij onzin, zodat de aanroeper de hele lijst kan
 * weigeren in plaats van er half een te accepteren. */
static uint8_t parsePrefix(const char* hex, size_t n, uint8_t* uit) {
  if (n == 0 || (n % 2) != 0 || n > PW_DEST_MAX * 2) return 0;
  for (size_t i = 0; i < n; i += 2) {
    int b = hexByte(hex + i);
    if (b < 0) return 0;
    uit[i / 2] = (uint8_t)b;
  }
  return (uint8_t)(n / 2);
}

/* 'aabbccdd,11223344' -> de lijst. Alles of niets: een fout ergens in de lijst
 * laat de oude lijst staan, want een half gezette bestemmingslijst is een node
 * die denkt dat hij kan waarschuwen en dat niet kan. */
static bool pwDestSet(const char* lijst) {
  if (lijst == NULL) { _dest_n = 0; return true; }
  if (*lijst == 0 || strcmp(lijst, "uit") == 0 || strcmp(lijst, "off") == 0) {
    _dest_n = 0;
    return true;
  }

  uint8_t tmp[PW_DEST_MAX_N][PW_DEST_MAX];
  uint8_t tmp_len[PW_DEST_MAX_N];
  uint8_t n = 0;

  const char* p = lijst;
  while (*p) {
    while (*p == ' ' || *p == ',') p++;
    if (*p == 0) break;
    const char* e = p;
    while (*e && *e != ',' && *e != ' ') e++;
    if (n >= PW_DEST_MAX_N) return false;
    uint8_t len = parsePrefix(p, (size_t)(e - p), tmp[n]);
    if (len == 0) return false;
    tmp_len[n] = len;
    n++;
    p = e;
  }
  if (n == 0) return false;

  memcpy(_dest, tmp, sizeof(_dest));
  memcpy(_dest_len, tmp_len, sizeof(_dest_len));
  _dest_n = n;
  return true;
}

static void pwDestHex(char* uit, size_t max) {
  if (max == 0) return;
  uit[0] = 0;
  size_t p = 0;
  for (uint8_t i = 0; i < _dest_n; i++) {
    if (i && p + 1 < max) uit[p++] = ',';
    for (uint8_t j = 0; j < _dest_len[i] && p + 3 <= max; j++) {
      snprintf(uit + p, max - p, "%02x", _dest[i][j]);
      p += 2;
    }
  }
  if (p < max) uit[p] = 0;
}

/* Het kanaal. Drie schrijfwijzen, en ze dekken precies de gevallen waarvoor
 * dit bedoeld is:
 *
 *   #naam      hashtag-kanaal. De sleutel zijn de eerste 16 bytes van
 *              sha256("#naam"), zoals docs/companion_protocol.md het
 *              beschrijft. Geen sleutel om te delen: wie de naam kent, kan
 *              meelezen. Dat is hier een eigenschap en geen lek -- observers
 *              moeten juist kunnen meelezen.
 *   publiek    het publieke kanaal met de algemeen bekende sleutel.
 *   <32 hex>   een eigen 128-bits sleutel, voor wie wel een afgesproken
 *              kanaal wil.
 *
 * Een kanaalbericht van deze node is NIET vertrouwelijk en niet geauthenticeerd:
 * de afzendernaam in "naam: tekst" is vrije tekst die iedereen met de sleutel
 * kan nabootsen. Daarom staat er in de melding niets dat geheim is. */
static bool pwChanSet(const char* arg) {
  if (arg == NULL || *arg == 0 || strcmp(arg, "uit") == 0 || strcmp(arg, "off") == 0) {
    _chan_on = false;
    _chan_label[0] = 0;
    return true;
  }
  if (strcmp(arg, "publiek") == 0 || strcmp(arg, "public") == 0) {
    memcpy(_chan_key, PW_PUBLIC_KEY, PW_CHAN_KEY);
    strncpy(_chan_label, "publiek", sizeof(_chan_label) - 1);
    _chan_label[sizeof(_chan_label) - 1] = 0;
    _chan_on = true;
    return true;
  }
  if (arg[0] == '#') {
    size_t n = strlen(arg);
    if (n < 2 || n >= PW_CHAN_LABEL) return false;
    mesh::Utils::sha256(_chan_key, PW_CHAN_KEY, (const uint8_t*)arg, (int)n);
    strncpy(_chan_label, arg, sizeof(_chan_label) - 1);
    _chan_label[sizeof(_chan_label) - 1] = 0;
    _chan_on = true;
    return true;
  }
  if (strlen(arg) == PW_CHAN_KEY * 2) {
    uint8_t tmp[PW_CHAN_KEY];
    for (int i = 0; i < PW_CHAN_KEY; i++) {
      int b = hexByte(arg + i * 2);
      if (b < 0) return false;
      tmp[i] = (uint8_t)b;
    }
    memcpy(_chan_key, tmp, PW_CHAN_KEY);
    snprintf(_chan_label, sizeof(_chan_label), "%.8s..", arg);
    _chan_on = true;
    return true;
  }
  return false;
}

static void pwChanHex(char* uit, size_t max) {
  if (max == 0) return;
  uit[0] = 0;
  for (int i = 0; i < PW_CHAN_KEY && (size_t)(i * 2 + 3) <= max; i++) {
    snprintf(uit + i * 2, max - i * 2, "%02x", _chan_key[i]);
  }
}

// ------------------------------------------------------------- persistentie

/* DE POORT, zoals PacketFilter hem gebruikt. Weigert BrownOut, dan blijft
 * _dirty staan en probeert pw_loop() het later nog eens: de instelling werkt
 * ondertussen gewoon, ze staat alleen nog niet in flash. */
static volatile bool _web_defer = false;   // een instelling vanaf de webserver: niet hier schrijven
static volatile bool _test_web = false;    // 'power test' vanaf de webserver: in de hoofdlus versturen

static void pwSave() {
  if (!_fs) return;
  if (_web_defer) { _dirty = true; return; }   // pw_loop() schrijft hem een ronde later, via dezelfde poort
  if (!brn_allow_write("powerwatch")) { _dirty = true; return; }

  char dest[PW_DEST_MAX_N * (PW_DEST_MAX * 2 + 1) + 1];
  pwDestHex(dest, sizeof(dest));
  char chan[PW_CHAN_KEY * 2 + 1];
  pwChanHex(chan, sizeof(chan));

  fs::File f = _fs->open(PW_CFG_FILE, "w", true);
  if (!f) { _dirty = true; return; }
  f.printf("{\"on\":%u,\"drop\":%u,\"rise\":%u,\"min\":%u,\"slope\":%u,"
           "\"hold\":%u,\"rep\":%u,\"dest\":\"%s\",\"chan\":\"%s\",\"clab\":\"%s\"}",
           _on ? 1u : 0u, (unsigned)_drop_mv, (unsigned)_rise_mv, (unsigned)_min_mv,
           (unsigned)_slope_lim, (unsigned)_hold_min, (unsigned)_repeat,
           dest, _chan_on ? chan : "", _chan_on ? _chan_label : "");
  f.close();
  _dirty = false;
}

static long jsonNum(const String& s, const char* key, long def) {
  int i = s.indexOf(key);
  if (i < 0) return def;
  i = s.indexOf(':', i);
  if (i < 0) return def;
  return s.substring(i + 1).toInt();
}

static bool jsonStr(const String& s, const char* key, char* uit, size_t max) {
  int i = s.indexOf(key);
  if (i < 0) return false;
  int c = s.indexOf(':', i);
  if (c < 0) return false;
  int a = s.indexOf('"', c);
  int b = (a >= 0) ? s.indexOf('"', a + 1) : -1;
  if (a < 0 || b <= a) return false;
  String v = s.substring(a + 1, b);
  if (v.length() >= max) return false;
  strncpy(uit, v.c_str(), max - 1);
  uit[max - 1] = 0;
  return true;
}

static void pwLoad() {
  if (!_fs) return;
  fs::File f = _fs->open(PW_CFG_FILE, "r");
  if (!f) return;                       // geen bestand: standaardwaarden
  String s = f.readString();
  f.close();

  _on     = jsonNum(s, "\"on\"",    1) != 0;
  long dr = jsonNum(s, "\"drop\"",  PW_DEF_DROP_MV);
  long ri = jsonNum(s, "\"rise\"",  PW_DEF_RISE_MV);
  long mi = jsonNum(s, "\"min\"",   PW_DEF_MIN_MV);
  long sl = jsonNum(s, "\"slope\"", PW_DEF_SLOPE);
  long ho = jsonNum(s, "\"hold\"",  PW_DEF_HOLD_MIN);
  long rp = jsonNum(s, "\"rep\"",   PW_DEF_REPEAT);

  if (dr >= 10 && dr <= 2000) _drop_mv   = (uint16_t)dr;
  if (ri >= 10 && ri <= 2000) _rise_mv   = (uint16_t)ri;
  if (mi >= 0  && mi <= 5000) _min_mv    = (uint16_t)mi;
  if (sl >= 0  && sl <= 5000) _slope_lim = (uint16_t)sl;
  if (ho >= 1  && ho <= 240)  _hold_min  = (uint16_t)ho;
  if (rp >= 0  && rp <= 10)   _repeat    = (uint8_t)rp;

  char buf[PW_DEST_MAX_N * (PW_DEST_MAX * 2 + 1) + 1];
  if (jsonStr(s, "\"dest\"", buf, sizeof(buf))) pwDestSet(buf);

  char chan[PW_CHAN_KEY * 2 + 1];
  if (jsonStr(s, "\"chan\"", chan, sizeof(chan)) && chan[0]) {
    if (pwChanSet(chan)) {
      /* Het etiket apart bewaard: uit de sleutel alleen is niet te zien dat hij
       * van '#storing' kwam, en dat is nu juist wat iemand in de status wil
       * lezen. */
      char lab[PW_CHAN_LABEL];
      if (jsonStr(s, "\"clab\"", lab, sizeof(lab)) && lab[0]) {
        strncpy(_chan_label, lab, sizeof(_chan_label) - 1);
        _chan_label[sizeof(_chan_label) - 1] = 0;
      }
    }
  }
}

// --------------------------------------------------------------- de melding

/* ===========================================================================
 * DE VERZENDWEG. Klein en op zichzelf staand, zodat hij ook door een andere
 * module gebruikt kan worden (en zodat twee van zulke modules desnoods tot een
 * implementatie zijn samen te voegen).
 *
 * WAT HIJ RAAKT: alleen de radio. createDatagram()/createGroupDatagram() halen
 * een pakket uit de pool en vullen het; sendDirect()/sendFloodScoped() leggen
 * het in de zendwachtrij van de Dispatcher en keren meteen terug. Er zit geen
 * socket, geen MQTT, geen DNS en geen wifi-aanroep in dit pad, en er is niets
 * dat kan blokkeren of op een time-out kan lopen. Dat is geen detail maar de
 * hele opzet: bij een netstoring is alles behalve de mesh weg.
 *
 * WAT HIJ NIET DOET: wachten op een ACK. Een DM wordt door de ontvanger
 * bevestigd, maar die bevestiging komt hier niet terug; een kanaalbericht wordt
 * helemaal niet bevestigd. Daarom de herhaling, zie PW_REPEAT_MS.
 * ========================================================================= */

/* Een DM naar elk ingesteld contact. MyMesh::ohSendAlert() doet het werk: het
 * zoekt het contact in de toegangslijst, bouwt een TXT_MSG en stuurt hem direct
 * als het pad bekend is en anders als flood binnen de eigen regio-scope.
 * Geeft het aantal dat vertrok. */
static int pwSendDM(const char* tekst) {
  if (_mesh == NULL) return 0;
  int ok = 0;
  for (uint8_t i = 0; i < _dest_n; i++) {
    if (_mesh->ohSendAlert(_dest[i], _dest_len[i], tekst)) ok++;
    else _meld_fail++;
  }
  _meld_dm += ok;
  return ok;
}

/* Een groepsbericht naar het ingestelde kanaal. Zelfde opbouw als
 * BaseChatMesh::sendGroupMessage(): tijdstempel(4), soort(1, TXT_TYPE_PLAIN),
 * dan de platte tekst "afzender: bericht". De kanaalhash is sha256(sleutel)[0],
 * precies zoals addChannel() hem berekent, en de versleuteling doet
 * createGroupDatagram() met encryptThenMAC.
 *
 * Een repeater heeft geen kanalenlijst (hij hoeft er geen te kunnen LEZEN), dus
 * het kanaal wordt hier ter plekke opgebouwd uit de bewaarde sleutel. Daarom
 * past dit in een eigen module zonder iets aan de mesh te veranderen. */
static bool pwSendChan(const char* afzender, const char* tekst) {
  if (!_chan_on || _mesh == NULL) return false;
  /* Het bouwen van het groepspakket staat in MyMesh::sendChannelText(), waar
   * ook IpMonitor het vandaan haalt. Twee kopieen van dezelfde pakketopbouw
   * lopen bij de eerste protocolwijziging uit elkaar, en dat merk je dan op
   * een dak. */
  if (!_mesh->sendChannelText(_chan_key, PW_CHAN_KEY, afzender, tekst)) {
    _meld_fail++;
    return false;
  }
  _meld_ch++;
  return true;
}

static const char* pwNaam() {
  const char* n = _mesh ? _mesh->getNodeName() : NULL;
  return (n && *n) ? n : "repeater";
}

/* Eén melding de lucht in, over beide wegen. Stil als er niets is ingesteld --
 * dat is de standaard, en wie geen bestemming koos wil geen berichten.
 *
 * De rem staat HIER en niet bij de aanroepers, zodat geen enkel pad eromheen
 * kan -- ook 'power test' niet. */
static uint8_t _last_via = 0;      // wat de laatste pwMeld() haalde, voor de meldingenlijst (AlertLog)

static bool pwMeld(const char* tekst) {
  _last_via = 0;
  if (_mesh == NULL) return false;
  if (_dest_n == 0 && !_chan_on) return false;
  if (_last_meld != 0 && (millis() - _last_meld) < PW_MELD_DEDUP_MS) {
    Serial.printf("PowerWatch: melding geremd (binnen %lu s): %s\n",
                  PW_MELD_DEDUP_MS / 1000UL, tekst);
    return false;
  }
  _last_meld = millis();

  int dm = pwSendDM(tekst);
  bool ch = pwSendChan(pwNaam(), tekst);
  _last_via = (uint8_t)((dm > 0 ? 1 : 0) | (ch ? 2 : 0));       // 1 = DM, 2 = kanaal; zie AlogVia

  Serial.printf("PowerWatch: melding %s (%d/%u DM, kanaal %s): %s\n",
                (dm > 0 || ch) ? "verstuurd" : "NIET verstuurd",
                dm, (unsigned)_dest_n,
                _chan_on ? (ch ? "ok" : "MISLUKT") : "uit", tekst);
  return (dm > 0 || ch);
}

/* Een melding in de wachtrij zetten in plaats van hem meteen te versturen.
 * Er is er maar een tegelijk nodig: er loopt hoogstens een gebeurtenis, en een
 * nieuwere tekst over dezelfde gebeurtenis mag de oude vervangen. */
static bool _pending_herstel = false;   // de wachtende melding is een 'lading terug'

static void pwQueue(const char* tekst, bool herstel = false) {
  _pending_herstel = herstel;
  strncpy(_pending_tekst, tekst, sizeof(_pending_tekst) - 1);
  _pending_tekst[sizeof(_pending_tekst) - 1] = 0;
  _pending = true;
  _pending_tries = 0;
}

// ------------------------------------------------------------ geschiedenis

static void pwHistPush(uint16_t mv) {
  _hist[_hist_i] = mv;
  _hist_i = (uint8_t)((_hist_i + 1) % PW_HIST_N);
  if (_hist_n < PW_HIST_N) _hist_n++;
}

/* Gemeten verloop in mV per uur over hoogstens het laatste uur (vier stappen).
 * Een METING, geen voorspelling -- zie "GEEN LOOPTIJD" in PowerWatch.h. */
int16_t pw_slope_mv_h() {
  if (_hist_n < 2) return 0;
  int steps = _hist_n - 1;
  if (steps > 4) steps = 4;
  int nieuw = (_hist_i + PW_HIST_N - 1) % PW_HIST_N;
  int oud   = (_hist_i + PW_HIST_N - 1 - steps) % PW_HIST_N;
  int32_t d = (int32_t)_hist[nieuw] - (int32_t)_hist[oud];
  int32_t minuten = (int32_t)steps * (int32_t)(PW_HIST_MS / 60000UL);
  if (minuten <= 0) return 0;
  long v = (d * 60L) / minuten;
  if (v >  30000) v =  30000;
  if (v < -30000) v = -30000;
  return (int16_t)v;
}

// ------------------------------------------------------------------- begin

uint16_t pw_trigger_mv() {
  if (_ref_mv == 0) return _min_mv;        // nog niets geleerd
  uint16_t rel = (_ref_mv > _drop_mv) ? (uint16_t)(_ref_mv - _drop_mv) : 0;
  /* De absolute drempel is een TWEEDE trigger, geen vervanger: welke van de
   * twee het eerst gehaald wordt, telt. In de status tonen we daarom de
   * hoogste van de twee -- dat is de spanning waarbij er daadwerkelijk iets
   * gaat gebeuren. */
  return (_min_mv > rel) ? _min_mv : rel;
}

void pw_begin(fs::FS& fs, MyMesh* mesh) {
  _fs = &fs;
  _mesh = mesh;
  memset(_hist, 0, sizeof(_hist));
  memset(_dest, 0, sizeof(_dest));
  memset(_dest_len, 0, sizeof(_dest_len));
  _chan_label[0] = 0;

  pwLoad();

  _mv = brn_known() ? brn_mv() : 0;

#if defined(ESP32)
  if (_rtc_magic == PW_RTC_MAGIC) {
    _state     = (PwState)_rtc_state;
    _ref_mv    = _rtc_ref;
    _low_mv    = _rtc_low;
    _meld_done = _rtc_meld;
  } else {
    _rtc_magic = PW_RTC_MAGIC;
  }
#endif

  if (_ref_mv == 0 && _mv != 0) _ref_mv = _mv;   // eerste ijkpunt
  if (_mv != 0) pwHistPush(_mv);

  _arm_at      = millis() + PW_WARMUP_MS;
  _next_sample = millis() + PW_SAMPLE_MS;
  _hist_at     = millis() + PW_HIST_MS;
  _state_since = millis();
  _next_repeat = millis() + PW_REPEAT_MS;

  /* WAT DE NODE MEET, bij elke start op de console. Dit is de reden dat de
   * drempels van deze module te kalibreren zijn zonder te gokken: hier staat
   * de werkelijke spanning van DEZE opstelling, de referentie die daaruit
   * volgt, en de spanning waaronder het alarm afgaat. Wie die trigger te dicht
   * bij de laadspanning ziet staan, weet het meteen -- in plaats van er
   * maanden later achter te komen dat er nooit iets is afgegaan. */
  char dest[PW_DEST_MAX_N * (PW_DEST_MAX * 2 + 1) + 1];
  pwDestHex(dest, sizeof(dest));
  Serial.printf("PowerWatch: %s -- meting %u mV (accu %u%%, %s), referentie %u mV, "
                "alarm onder %u mV (val %u mV, min %u mV, helling %u mV/u), hold %u min\n",
                _on ? "aan" : "UIT",
                (unsigned)_mv, (unsigned)brn_pct(),
                brn_charging() ? "laadt" : "geen stijging gezien",
                (unsigned)_ref_mv, (unsigned)pw_trigger_mv(),
                (unsigned)_drop_mv, (unsigned)_min_mv, (unsigned)_slope_lim,
                (unsigned)_hold_min);
  Serial.printf("PowerWatch: bestemming %s contact(en) [%s], kanaal %s\n",
                _dest_n ? "" : "geen", _dest_n ? dest : "-",
                _chan_on ? _chan_label : "uit");
  if (_dest_n == 0 && !_chan_on) {
    Serial.println("PowerWatch: niets ingesteld -- 'power naar <hex[,hex]>' en/of "
                   "'power kanaal #naam'; zonder bestemming wordt er niets gemeld");
  }
  if (_state == PW_BATT) {
    Serial.println("PowerWatch: stond bij de vorige start al op 'geen lading' -- "
                   "toestand hersteld uit RTC-geheugen, geen nieuw alarm");
  }
}

// -------------------------------------------------------------------- loop

static void pwBewaar() {
#if defined(ESP32)
  _rtc_state = (uint8_t)_state;
  _rtc_ref   = _ref_mv;
  _rtc_low   = _low_mv;
  _rtc_meld  = _meld_done;
#endif
}

static void pwSetState(PwState s) {
  _state = s;
  _state_since = millis();
  _hold = 0;
  _meld_done = 0;
  _next_repeat = millis() + PW_REPEAT_MS;
  pwBewaar();
}

static void pwEval() {
  if (!brn_known()) { _hold = 0; return; }    // geen bruikbare meting: niets beweren
  uint16_t mv = brn_mv();
  if (mv == 0) { _hold = 0; return; }
  _mv = mv;

  if (_hist_at == 0 || passedMs(_hist_at)) {
    _hist_at = millis() + PW_HIST_MS;
    pwHistPush(_mv);
  }

  if (!_on) { _hold = 0; return; }

  /* Eerst de openstaande melding. Vooraan en niet achteraan: een alarm dat al
   * vastgesteld is, is belangrijker dan het volgende oordeel. */
  if (_pending) {
    bool gemeld = pwMeld(_pending_tekst);
    /* In de RAM-ring (AlertLog), niet naar flash. Een geslaagde melding altijd;
     * een mislukte alleen bij de EERSTE poging, anders staat dezelfde storing
     * twintig keer in de lijst terwijl hij tien minuten lang wordt geprobeerd. */
    if (gemeld) alog_add(ALOG_POWER, "voeding", _pending_tekst, _pending_herstel, _last_via, millis());
    else if (_pending_tries == 0) alog_add(ALOG_POWER, "voeding", _pending_tekst, _pending_herstel, ALOG_VIA_NIET, millis());
    if (gemeld) {
      _pending = false;
      if (_meld_done < 255) _meld_done++;
      pwBewaar();
    } else if (++_pending_tries >= PW_PENDING_TRIES) {
      _pending = false;
      Serial.printf("PowerWatch: melding opgegeven na %d pogingen: %s\n",
                    PW_PENDING_TRIES, _pending_tekst);
    }
  }

  const bool armed = passedMs(_arm_at);
  const bool laadt = brn_charging();   // de laaddetectie van BrownOut, niet een tweede

  switch (_state) {
    case PW_WARMUP:
      /* Leren, niet oordelen. Het hoogwatermerk is de rustspanning van deze
       * opstelling, en die kent alleen deze node. */
      if (_mv > _ref_mv) _ref_mv = _mv;
      if (armed && _ref_mv != 0) { pwSetState(PW_NET); pwBewaar(); }
      break;

    case PW_NET: {
      if (_mv > _ref_mv) _ref_mv = _mv;

      /* Drie onafhankelijke redenen om aan te slaan; de eerste is de echte.
       *   relatief: zoveel onder de geleerde referentie. Kan niet stilletjes
       *             nooit aanslaan, want elke ontlading passeert hem.
       *   absoluut: alleen als iemand 'power min' heeft gezet, als vangnet
       *             voor het geval de referentie ooit verkeerd geleerd is.
       *   helling:  alleen als iemand 'power helling' heeft gezet. Slaat
       *             EERDER aan dan de relatieve drempel bij een trage
       *             ontlading -- een daling van 15 mV/u is na een uur te meten,
       *             terwijl 60 mV dan nog vier uur weg is. */
      int16_t h = pw_slope_mv_h();
      bool relatief = (_ref_mv > _drop_mv) && ((uint32_t)_mv + _drop_mv <= _ref_mv);
      bool absoluut = (_min_mv != 0) && (_mv <= _min_mv);
      bool dalend   = (_slope_lim != 0) && (h <= -(int16_t)_slope_lim) && (_hist_n >= 5);

      if ((relatief || absoluut || dalend) && !laadt && armed) {
        if (_hold < 0xFFFF) _hold++;
        if (_hold >= holdSamples()) {
          _reden = relatief ? "val" : (absoluut ? "min" : "helling");
          _low_mv = _mv;
          _events++;
          pwSetState(PW_BATT);
          Serial.printf("PowerWatch: geen lading meer (%s) -- %u mV, referentie %u mV, "
                        "%d mV/u, accu %u%%\n",
                        _reden, (unsigned)_mv, (unsigned)_ref_mv, (int)h,
                        (unsigned)brn_pct());
          char tekst[PW_TEXT_MAX];
          snprintf(tekst, sizeof(tekst),
                   "GEEN LADING MEER -- %u mV, %u onder ref %u mV, %d mV/u, accu %u%% (%s)",
                   (unsigned)_mv, (unsigned)((_ref_mv > _mv) ? _ref_mv - _mv : 0),
                   (unsigned)_ref_mv, (int)h, (unsigned)brn_pct(), _reden);
          pwQueue(tekst);
          pwBewaar();
        }
      } else {
        _hold = 0;
      }
      break;
    }

    case PW_BATT: {
      if (_mv < _low_mv || _low_mv == 0) _low_mv = _mv;

      /* Herstel: duidelijk boven het laagste punt van DEZE storing, of
       * BrownOut ziet weer een stijging. Vanaf het laagste punt en niet vanaf
       * de referentie, want een lader die net begint haalt die referentie nog
       * lang niet -- en dan zou het herstel pas uren later gemeld worden. */
      bool terug = laadt || ((uint32_t)_mv >= (uint32_t)_low_mv + _rise_mv);

      if (terug && armed) {
        if (_hold < 0xFFFF) _hold++;
        if (_hold >= holdSamples()) {
          unsigned long minuten = (millis() - _state_since) / 60000UL;
          /* De referentie opnieuw leren vanaf hier. De oude piek hoorde bij de
           * vorige lading; hem laten staan zou betekenen dat de node meteen
           * weer "60 mV eronder" ziet en opnieuw alarm slaat. */
          _ref_mv = _mv;
          pwSetState(PW_NET);
          Serial.printf("PowerWatch: lading terug -- %u mV na %lu min, nieuwe referentie %u mV\n",
                        (unsigned)_mv, minuten, (unsigned)_ref_mv);
          char tekst[PW_TEXT_MAX];
          snprintf(tekst, sizeof(tekst),
                   "lading terug -- %u mV, %lu min zonder, accu %u%%",
                   (unsigned)_mv, minuten, (unsigned)brn_pct());
          pwQueue(tekst, true);
          pwBewaar();
          break;
        }
      } else {
        _hold = 0;
      }

      /* Herhalen zolang de storing duurt, hoogstens _repeat keer. Zie
       * PW_REPEAT_MS: zonder zichtbare ACK is een enkel verloren pakket
       * hetzelfde als geen waarschuwing. */
      if (!_pending && _meld_done != 0 && _meld_done <= _repeat && passedMs(_next_repeat)) {
        _next_repeat = millis() + PW_REPEAT_MS;
        char tekst[PW_TEXT_MAX];
        unsigned long minuten = (millis() - _state_since) / 60000UL;
        snprintf(tekst, sizeof(tekst),
                 "nog steeds geen lading -- %u mV, %lu min, %d mV/u, accu %u%%",
                 (unsigned)_mv, minuten, (int)pw_slope_mv_h(), (unsigned)brn_pct());
        pwQueue(tekst);
      }
      break;
    }
  }
}

void pw_loop() {
  if (_test_web) {
    _test_web = false;
    char r[160];
    pw_handle_command("power test", r, sizeof(r));
    Serial.printf("PowerWatch: test (vanaf de beheerpagina): %s\n", r);
  }
  if (_dirty) pwSave();               // eerder geweigerd door BrownOut: opnieuw
  if (!passedMs(_next_sample)) return;
  _next_sample = millis() + PW_SAMPLE_MS;
  pwEval();
}

// ------------------------------------------------------------------ uitlezen

PwState  pw_state()   { return _state; }
bool     pw_enabled() { return _on; }
uint16_t pw_mv()      { return _mv; }
uint16_t pw_ref_mv()  { return _ref_mv; }
uint32_t pw_events()  { return _events; }
uint32_t pw_since_s() { return (uint32_t)((millis() - _state_since) / 1000UL); }

// -------------------------------------------------------------------- uitvoer

static const char* pwStateNl() {
  switch (_state) {
    case PW_NET:  return "voeding ok";
    case PW_BATT: return "GEEN LADING";
    default:      return "nog aan het leren";
  }
}

void pw_status_nl(char* uit, size_t max) {
  if (!uit || max == 0) return;
  if (!_on) { snprintf(uit, max, "power uit"); return; }
  if (!brn_known()) {
    snprintf(uit, max, "power aan, geen bruikbare spanningsmeting");
    return;
  }

  uint32_t s = pw_since_s();
  char duur[24];
  if (s < 3600) snprintf(duur, sizeof(duur), "%lu min", (unsigned long)(s / 60));
  else          snprintf(duur, sizeof(duur), "%lu u %lu min",
                         (unsigned long)(s / 3600), (unsigned long)((s % 3600) / 60));

  char rem[32];
  rem[0] = 0;
  if (_hold != 0) snprintf(rem, sizeof(rem), ", %u/%u metingen",
                           (unsigned)_hold, (unsigned)holdSamples());

  /* Past met opzet binnen de 155 bytes van een CLI-antwoord over de mesh: een
   * statusregel die halverwege afgekapt wordt, verliest precies het staartje
   * (bestemming en aantal storingen) dat je op afstand wil lezen. */
  snprintf(uit, max,
           "%s, %u mV (ref %u, alarm <%u), %d mV/u, %s%s, accu %u%%%s, "
           "val %u/terug %u/min %u/hel %u, %u cont%s%s, %lu storing%s",
           pwStateNl(), (unsigned)_mv, (unsigned)_ref_mv, (unsigned)pw_trigger_mv(),
           (int)pw_slope_mv_h(), duur, rem, (unsigned)brn_pct(),
           brn_charging() ? " (laadt)" : "",
           (unsigned)_drop_mv, (unsigned)_rise_mv, (unsigned)_min_mv,
           (unsigned)_slope_lim, (unsigned)_dest_n,
           _chan_on ? "+kan " : "", _chan_on ? _chan_label : "",
           (unsigned long)_events, _pending ? ", MELDING WACHT" : "");
}

int pw_fill_json(char* uit, size_t max) {
  if (!uit || max == 0) return 0;
  int n = snprintf(uit, max,
    "\"pw\":{\"on\":%u,\"st\":%u,\"mv\":%u,\"ref\":%u,\"trig\":%u,\"slope\":%d,"
    "\"since\":%lu,\"events\":%lu,\"why\":\"%s\",\"drop\":%u,\"rise\":%u,\"min\":%u,"
    "\"slim\":%u,\"hold\":%u,\"rep\":%u,\"dest\":%u,\"chan\":%u,"
    "\"dm\":%lu,\"ch\":%lu,\"fail\":%lu}",
    _on ? 1u : 0u, (unsigned)_state, (unsigned)_mv, (unsigned)_ref_mv,
    (unsigned)pw_trigger_mv(), (int)pw_slope_mv_h(),
    (unsigned long)pw_since_s(), (unsigned long)_events, _reden,
    (unsigned)_drop_mv, (unsigned)_rise_mv, (unsigned)_min_mv, (unsigned)_slope_lim,
    (unsigned)_hold_min, (unsigned)_repeat, (unsigned)_dest_n, _chan_on ? 1u : 0u,
    (unsigned long)_meld_dm, (unsigned long)_meld_ch, (unsigned long)_meld_fail);
  if (n < 0 || (size_t)n >= max) return 0;
  return n;
}

// ------------------------------------------------------------------------ CLI

static const char* pwArg(const char* a, const char* key) {
  size_t n = strlen(key);
  if (strncmp(a, key, n) != 0) return NULL;
  const char* p = a + n;
  if (*p != 0 && *p != ' ') return NULL;
  while (*p == ' ') p++;
  return p;
}

/* De laatste twaalf kwartierwaarden, oud -> nieuw. DIT is het gereedschap
 * waarmee je de drempels zet zonder te gokken: hier staat wat de opstelling
 * werkelijk doet, inclusief de laadspanning waar het zusterproject naast zat. */
static void pwVerloop(char* reply, size_t reply_max) {
  if (_hist_n == 0) { snprintf(reply, reply_max, "verloop: nog niets gemeten"); return; }
  int toon = _hist_n; if (toon > 12) toon = 12;
  int p = snprintf(reply, reply_max, "verloop %d x %lu min, oud->nieuw:",
                   toon, (unsigned long)(PW_HIST_MS / 60000UL));
  for (int k = toon; k >= 1 && p > 0 && (size_t)p < reply_max; k--) {
    int idx = (_hist_i + PW_HIST_N - k) % PW_HIST_N;
    p += snprintf(reply + p, reply_max - p, " %u", (unsigned)_hist[idx]);
  }
  if (p > 0 && (size_t)p < reply_max) {
    snprintf(reply + p, reply_max - p, " | nu %u, ref %u", (unsigned)_mv, (unsigned)_ref_mv);
  }
}

bool pw_handle_command(const char* cmd, char* reply, size_t reply_max) {
  if (cmd == NULL || memcmp(cmd, "power", 5) != 0) return false;
  /* 'poweroff' en 'powersaving' zijn van de standaard-CLI; die mogen we niet
   * opslokken. Alleen een kaal 'power' of 'power <iets>' is van ons. */
  if (cmd[5] != 0 && cmd[5] != ' ') return false;

  const char* a = cmd + 5;
  while (*a == ' ') a++;
  const char* v;

  if (*a == 0) { pw_status_nl(reply, reply_max); return true; }

  if (strcmp(a, "on") == 0 || strcmp(a, "aan") == 0) {
    _on = true; pwSave();
    snprintf(reply, reply_max, "OK - voedingsbewaking aan");
    return true;
  }
  if (strcmp(a, "off") == 0 || strcmp(a, "uit") == 0) {
    _on = false; _hold = 0; pwSave();
    snprintf(reply, reply_max, "OK - voedingsbewaking UIT; geen meldingen meer");
    return true;
  }
  if ((v = pwArg(a, "naar")) != NULL) {
    if (*v == 0) {
      char hex[PW_DEST_MAX_N * (PW_DEST_MAX * 2 + 1) + 1];
      pwDestHex(hex, sizeof(hex));
      snprintf(reply, reply_max, "power naar %s", _dest_n ? hex : "uit");
      return true;
    }
    if (!pwDestSet(v)) {
      snprintf(reply, reply_max, "Err - max %d prefixen van elk max %d bytes hex, of 'uit'",
               PW_DEST_MAX_N, PW_DEST_MAX);
      return true;
    }
    pwSave();
    char hex[PW_DEST_MAX_N * (PW_DEST_MAX * 2 + 1) + 1];
    pwDestHex(hex, sizeof(hex));
    snprintf(reply, reply_max, "OK - %u contact(en): %s%s", (unsigned)_dest_n,
             _dest_n ? hex : "uit",
             _dest_n ? " (elk moet hier kunnen inloggen)" : "");
    return true;
  }
  if ((v = pwArg(a, "kanaal")) != NULL) {
    if (*v == 0) {
      if (!_chan_on) { snprintf(reply, reply_max, "power kanaal uit"); return true; }
      char hex[PW_CHAN_KEY * 2 + 1];
      pwChanHex(hex, sizeof(hex));
      snprintf(reply, reply_max, "power kanaal %s (%s)", _chan_label, hex);
      return true;
    }
    if (!pwChanSet(v)) {
      snprintf(reply, reply_max, "Err - kanaal #naam, 'publiek', %d hextekens of 'uit'",
               PW_CHAN_KEY * 2);
      return true;
    }
    pwSave();
    if (!_chan_on) { snprintf(reply, reply_max, "OK - kanaal uit"); return true; }
    char hex[PW_CHAN_KEY * 2 + 1];
    pwChanHex(hex, sizeof(hex));
    snprintf(reply, reply_max, "OK - kanaal %s (%s); meelezen kan iedereen met deze sleutel",
             _chan_label, hex);
    return true;
  }
  if ((v = pwArg(a, "val")) != NULL) {
    if (*v == 0) { snprintf(reply, reply_max, "power val %u mV (alarm onder %u mV)",
                            (unsigned)_drop_mv, (unsigned)pw_trigger_mv()); return true; }
    long m = atol(v);
    if (m < 10 || m > 2000) { snprintf(reply, reply_max, "Err - val 10..2000 (mV)"); return true; }
    _drop_mv = (uint16_t)m; pwSave();
    snprintf(reply, reply_max, "OK - alarm %u mV onder de referentie (%u mV) = onder %u mV",
             (unsigned)_drop_mv, (unsigned)_ref_mv, (unsigned)pw_trigger_mv());
    return true;
  }
  if ((v = pwArg(a, "terug")) != NULL) {
    if (*v == 0) { snprintf(reply, reply_max, "power terug %u mV", (unsigned)_rise_mv); return true; }
    long m = atol(v);
    if (m < 10 || m > 2000) { snprintf(reply, reply_max, "Err - terug 10..2000 (mV)"); return true; }
    _rise_mv = (uint16_t)m; pwSave();
    snprintf(reply, reply_max, "OK - herstel %u mV boven het laagste punt", (unsigned)_rise_mv);
    return true;
  }
  if ((v = pwArg(a, "min")) != NULL) {
    if (*v == 0) {
      if (_min_mv == 0) snprintf(reply, reply_max, "power min uit (alleen relatief)");
      else snprintf(reply, reply_max, "power min %u mV", (unsigned)_min_mv);
      return true;
    }
    if (strcmp(v, "uit") == 0 || strcmp(v, "off") == 0) {
      _min_mv = 0; pwSave();
      snprintf(reply, reply_max, "OK - absolute drempel uit");
      return true;
    }
    long m = atol(v);
    if (m < 2500 || m > 5000) { snprintf(reply, reply_max, "Err - min 2500..5000 (mV) of 'uit'"); return true; }
    _min_mv = (uint16_t)m; pwSave();
    snprintf(reply, reply_max, "OK - ook alarm onder %u mV (nu: onder %u mV)",
             (unsigned)_min_mv, (unsigned)pw_trigger_mv());
    return true;
  }
  if ((v = pwArg(a, "helling")) != NULL) {
    if (*v == 0) {
      if (_slope_lim == 0) snprintf(reply, reply_max, "power helling uit");
      else snprintf(reply, reply_max, "power helling %u mV/u (nu %d mV/u)",
                    (unsigned)_slope_lim, (int)pw_slope_mv_h());
      return true;
    }
    if (strcmp(v, "uit") == 0 || strcmp(v, "off") == 0) {
      _slope_lim = 0; pwSave();
      snprintf(reply, reply_max, "OK - hellingdrempel uit");
      return true;
    }
    long m = atol(v);
    if (m < 5 || m > 5000) { snprintf(reply, reply_max, "Err - helling 5..5000 (mV/u) of 'uit'"); return true; }
    _slope_lim = (uint16_t)m; pwSave();
    snprintf(reply, reply_max, "OK - ook alarm bij een daling van %u mV/u of meer (nu %d)",
             (unsigned)_slope_lim, (int)pw_slope_mv_h());
    return true;
  }
  if ((v = pwArg(a, "hold")) != NULL) {
    if (*v == 0) { snprintf(reply, reply_max, "power hold %u min (%u metingen)",
                            (unsigned)_hold_min, (unsigned)holdSamples()); return true; }
    long m = atol(v);
    if (m < 1 || m > 240) { snprintf(reply, reply_max, "Err - hold 1..240 (min)"); return true; }
    _hold_min = (uint16_t)m; pwSave();
    snprintf(reply, reply_max, "OK - %u min bevestigen (%u metingen)",
             (unsigned)_hold_min, (unsigned)holdSamples());
    return true;
  }
  if ((v = pwArg(a, "herhaal")) != NULL) {
    if (*v == 0) { snprintf(reply, reply_max, "power herhaal %u (elke %lu min)",
                            (unsigned)_repeat, (unsigned long)(PW_REPEAT_MS / 60000UL)); return true; }
    long n = atol(v);
    if (n < 0 || n > 10) { snprintf(reply, reply_max, "Err - herhaal 0..10"); return true; }
    _repeat = (uint8_t)n; pwSave();
    snprintf(reply, reply_max, "OK - hoogstens %u herhalingen per storing", (unsigned)_repeat);
    return true;
  }
  if (strcmp(a, "ijk") == 0) {
    /* "Dit is normaal, leer het opnieuw." Ook de weg terug uit een VALS alarm:
     * de referentie gaat naar de huidige meting en de toestand naar 'voeding
     * ok', zonder herstelmelding -- er is immers niets hersteld. */
    if (!brn_known()) { snprintf(reply, reply_max, "Err - geen bruikbare meting"); return true; }
    _mv = brn_mv();
    _ref_mv = _mv;
    _low_mv = 0;
    pwSetState(PW_NET);
    pwBewaar();
    snprintf(reply, reply_max, "OK - referentie %u mV, alarm onder %u mV",
             (unsigned)_ref_mv, (unsigned)pw_trigger_mv());
    return true;
  }
  if (strcmp(a, "verloop") == 0) { pwVerloop(reply, reply_max); return true; }
  if (strcmp(a, "test") == 0) {
    if (_dest_n == 0 && !_chan_on) {
      snprintf(reply, reply_max, "Err - geen bestemming ('power naar <hex>' / 'power kanaal #naam')");
      return true;
    }
    char tekst[PW_TEXT_MAX];
    snprintf(tekst, sizeof(tekst),
             "test voedingsbewaking -- %u mV, ref %u mV, alarm onder %u mV, accu %u%%",
             (unsigned)_mv, (unsigned)_ref_mv, (unsigned)pw_trigger_mv(),
             (unsigned)brn_pct());
    bool ok = pwMeld(tekst);
    alog_add(ALOG_POWER, "voeding", tekst, false, ok ? _last_via : (uint8_t)ALOG_VIA_NIET, millis());
    snprintf(reply, reply_max, ok ? "OK - test verstuurd naar %u contact(en)%s"
                                  : "Err - niets verstuurd (sleutel onbekend, pool vol of geremd)",
             (unsigned)_dest_n, _chan_on ? " en het kanaal" : "");
    return true;
  }
  if (strcmp(a, "nu") == 0 || strcmp(a, "now") == 0) {
    pwEval();
    pw_status_nl(reply, reply_max);
    return true;
  }

  snprintf(reply, reply_max,
           "Err - power [on|uit|naar <hex[,hex]>|kanaal <#naam|publiek|hex32|uit>|"
           "val <mV>|terug <mV>|min <mV>|helling <mV/u>|hold <min>|herhaal <n>|"
           "ijk|verloop|test|nu]");
  return true;
}

// ------------------------------------------------------ GET /api/pw (beheerpagina)

size_t pw_detail_json(char* out, size_t max, PwEscFn esc) {
  if (out == nullptr || esc == nullptr || max < 300) return 0;
  size_t p = 0;
  out[p++] = '{';
  int n = pw_fill_json(out + p, max - p);
  if (n <= 0) return 0;
  p += (size_t)n;

  int r = snprintf(out + p, max - p, ",\"dests\":[");
  if (r < 0 || (size_t)r >= max - p) return 0;
  p += (size_t)r;
  for (uint8_t i = 0; i < _dest_n; i++) {
    char hex[PW_DEST_MAX * 2 + 1];
    for (uint8_t b = 0; b < _dest_len[i] && b < PW_DEST_MAX; b++) snprintf(hex + b * 2, 3, "%02x", _dest[i][b]);
    hex[(_dest_len[i] < PW_DEST_MAX ? _dest_len[i] : PW_DEST_MAX) * 2] = 0;
    r = snprintf(out + p, max - p, "%s\"%s\"", i ? "," : "", hex);
    if (r < 0 || (size_t)r >= max - p) return 0;
    p += (size_t)r;
  }
  char el[PW_CHAN_LABEL * 2 + 4];
  esc(el, sizeof(el), _chan_label);
  r = snprintf(out + p, max - p, "],\"chan\":{\"on\":%u,\"label\":\"%s\"},\"hist\":[", _chan_on ? 1u : 0u, el);
  if (r < 0 || (size_t)r >= max - p) return 0;
  p += (size_t)r;
  for (int k = _hist_n; k >= 1; k--) {                 // oud -> nieuw
    int idx = (_hist_i + PW_HIST_N - k) % PW_HIST_N;
    r = snprintf(out + p, max - p, "%s%u", k == _hist_n ? "" : ",", (unsigned)_hist[idx]);
    if (r < 0 || (size_t)r >= max - p) return 0;
    p += (size_t)r;
  }
  r = snprintf(out + p, max - p, "],\"histmin\":%lu}", (unsigned long)(PW_HIST_MS / 60000UL));
  if (r < 0 || (size_t)r >= max - p) return 0;
  return p + (size_t)r;
}

bool pw_command_web(const char* arg, char* reply, size_t reply_max) {
  const char* a = arg ? arg : "";
  while (*a == ' ') a++;
  if (strcmp(a, "test") == 0) {
    _test_web = true;
    snprintf(reply, reply_max, "OK - testalarm staat klaar en vertrekt zo; kijk in de meldingenlijst of het aankwam");
    return true;
  }
  char cmd[140];
  snprintf(cmd, sizeof(cmd), "power %s", a);
  _web_defer = true;
  bool r = pw_handle_command(cmd, reply, reply_max);
  _web_defer = false;
  return r;
}
