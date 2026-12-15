#pragma once

#include <stdint.h>
#include <stddef.h>

/* ============================================================================
 * WifiAutoLogic -- de BESLISSING van de energiemodus 'netuitval', los van alle
 * hardware.
 *
 * WAAROM DIT EEN APART BESTAND IS. Alles wat hieronder staat is een pure
 * functie van (instellingen, toestand, waarnemingen, tijd) naar een actie. Er
 * is geen WiFi.h, geen millis(), geen bestandssysteem: alleen stdint. Daardoor
 * draait hetzelfde bestand ook op de pc, onder een gewone g++, en kan elk
 * scenario (alle AND/OR-combinaties, onbekende ingang, netuitval, terugkeer,
 * luistervenster, het startvenster, geforceerd) als tabel worden doorgerekend
 * voordat de node het ooit op een dak te zien krijgt. De test staat in
 * test/host_wifiauto/. De hardware-aanroepen (wifiSleep() en vrienden) staan
 * in MeshManagerNet.cpp en WifiAuto.cpp en beslissen NIETS.
 *
 * ----------------------------------------------------------------- het idee
 *
 * Bij netuitval valt de router weg, en een node die dan wifi + hotspot blijft
 * aanhouden brandt batterij voor niemand. Deze modus zet wifi zelf uit als een
 * REGEL lang genoeg waar is, en kijkt daarna met luistervensters of het net
 * terug is. De regel is een EN of een OF over ingangen die de gebruiker kiest.
 *
 * HET TRIGGER-SIGNAAL IS 'HET NETWERK IS WEG', NIET 'DE STROOM IS WEG'. De
 * voedingsbewaking meet achter de powerbank en ziet een netuitval niet zolang
 * de buffer levert. Daarom zijn er meerdere ingangen en kiest de gebruiker.
 *
 * ---------------------------------------------- drie waarden, geen twee
 *
 * Elke ingang is WAAR (T), ONWAAR (F) of ONBEKEND (U). ONBEKEND is geen
 * tussenstand maar de kern van de veiligheid: de netwerkingangen (verbinding,
 * ping, IpMonitor) zijn alleen te meten zolang wifi AAN staat. Staat hij uit,
 * dan zijn ze onbekend, en onbekend is NOOIT waar. Concreet (Kleene):
 *
 *   EN:  eerst een F -> F;  anders een U -> U;  anders T
 *   OF:  eerst een T -> T;  anders een U -> U;  anders F
 *
 * Alleen T uit de regel mag wifi uitzetten. U en F houden hem aan. Een regel
 * zonder ingang levert U (niet 'leeg is waar'): er gebeurt dan niets.
 *
 * ----------------------------------------------------------- de toestanden
 *
 *   IDLE    modus uit, of niet van toepassing (zuinige modus, veilige modus,
 *           regel zonder ingang). Doet niets en laat wifi met rust -- behalve
 *           dat een wifi die WIJ hadden uitgezet weer aan gaat.
 *   WATCH   wifi staat aan, de regel wordt live getoetst. Is hij ononderbroken
 *           `wait_min` minuten waar -> SLEEP. In de eerste `grace_min` minuten
 *           na het opstarten telt hij niet (een net geflashte node moet
 *           bereikbaar blijven), en ook niet zolang iemand handmatig wifi aan
 *           zette (`wifi ap`, `wifi connect`: hold).
 *   SLEEP   wifi uit. Alleen PowerWatch en het accupercentage zijn nog te
 *           zien. Elke `every_min` minuten, of zodra een van die twee ingangen
 *           verbetert (T -> niet-T: de lading is terug), volgt een venster.
 *   WINDOW  wifi kort aan. De regel wordt getoetst op alle ingangen: T ->
 *           weer uit, F -> wifi blijft aan en we gaan terug naar WATCH, U na
 *           `win_s` seconden -> ook aan (twijfel = aan).
 *
 * Wat NIET in deze toestanden zit en daarom altijd werkt: `wifi on <min>` en
 * `wifi ap` (die winnen van de regel, zie `blocked` en de SLEEP-tak), LoRa,
 * repeteren, adverts en de alarmen van PowerWatch en IpMonitor.
 * ==========================================================================*/

// ------------------------------------------------------------------ grenzen

/* Harde ondergrenzen EN bovengrenzen. Een typefout over de mesh ('wacht 0')
 * mag de node niet onbereikbaar maken, dus de grenzen zitten hier -- op ÉÉN
 * plek, en de CLI, het bestand en de site gebruiken allemaal deze. */
#define WA_WAIT_MIN        2      // minuten dat de regel waar moet zijn
#define WA_WAIT_MAX     1440
#define WA_WAIT_DEF       10
#define WA_EVERY_MIN       5      // minuten tussen twee luistervensters
#define WA_EVERY_MAX    1440
#define WA_EVERY_DEF      20
#define WA_WIN_MIN        20      // seconden dat een venster openstaat
#define WA_WIN_MAX       600
#define WA_WIN_DEF        60
#define WA_GRACE_MIN      10      // minuten na het opstarten dat alles aan blijft
#define WA_GRACE_MAX    1440
#define WA_GRACE_DEF      30
#define WA_BATT_LO         5      // accu-grens in procent
#define WA_BATT_HI        95
#define WA_BATT_DEF       50

/* Een venster moet minstens zoveel korter zijn dan het interval, anders is
 * 'uit' een formaliteit. */
#define WA_MIN_ASLEEP_S  120

#define WA_MANUAL_HOLD_MS   (30UL * 60UL * 1000UL)  // handmatig aangezet: zolang telt de regel niet
#define WA_TRIGGER_GAP_MS   (120UL * 1000UL)        // tussen twee vensters bij een 'lading terug'
#define WA_STA_FAIR_MS      15000UL                 // zo lang krijgt de verbinding in een venster
#define WA_PENDING_CAP_MS   (120UL * 1000UL)        // zo lang wachten op nog niet verzonden meldingen
#define WA_BATT_HYST            2                   // procent hysterese op de accu-ingang
#define WA_GW_FAILS             3                   // zoveel keer geen ping-antwoord op rij

// ----------------------------------------------------------------- ingangen

enum WaTri : uint8_t { WA_F = 0, WA_T = 1, WA_U = 2 };

/* Plaats in de ingangenlijst. Vier vaste, daarna de gekozen IpMonitor-monitors
 * (in de volgorde van de gekozen namen). */
enum WaIn {
  WA_IN_WIFI = 0,    // wifi-verbinding weg
  WA_IN_GW   = 1,    // gateway beantwoordt geen ping
  WA_IN_PW   = 2,    // PowerWatch: geen lading meer
  WA_IN_BATT = 3,    // accu onder de grens
  WA_IN_MON0 = 4     // eerste monitor
};
#define WA_NMON   16
#define WA_NIN    (WA_IN_MON0 + WA_NMON)
#define WA_FIXED_MASK 0x0Fu

/* Wat WEL en NIET te meten is terwijl wifi uit staat. */
inline bool waMeasurableOff(int i) { return i == WA_IN_PW || i == WA_IN_BATT; }

// ------------------------------------------------------------- instellingen

struct WaCfg {
  bool     on;          // de modus is gekozen; standaard UIT
  uint8_t  fixed;       // bit 0 wifi, 1 gateway, 2 lading, 3 accu
  bool     or_logic;    // false = EN, true = OF
  uint16_t wait_min;
  uint16_t every_min;
  uint16_t win_s;
  uint16_t grace_min;
  uint8_t  batt_pct;
  uint8_t  nmon;        // aantal gekozen monitors (namen staan in WifiAuto.cpp)
};

inline void waCfgDefaults(WaCfg* c) {
  c->on = false;
  c->fixed = 0;
  c->or_logic = false;
  c->wait_min = WA_WAIT_DEF;
  c->every_min = WA_EVERY_DEF;
  c->win_s = WA_WIN_DEF;
  c->grace_min = WA_GRACE_DEF;
  c->batt_pct = WA_BATT_DEF;
  c->nmon = 0;
}

/* Wat de regel combineert, als bitmasker over WaIn. */
inline uint32_t waSelMask(const WaCfg& c) {
  uint32_t m = (uint32_t)(c.fixed & WA_FIXED_MASK);
  uint8_t n = c.nmon > WA_NMON ? (uint8_t)WA_NMON : c.nmon;
  for (uint8_t i = 0; i < n; i++) m |= (1u << (WA_IN_MON0 + i));
  return m;
}

/* Alle grenzen en hun onderlinge verband. Gebruikt bij het laden, zodat een
 * beschadigd bestand NIET half geldt: ongeldig = alles standaard en UIT. */
inline bool waCfgValid(const WaCfg& c) {
  if (c.wait_min  < WA_WAIT_MIN  || c.wait_min  > WA_WAIT_MAX)  return false;
  if (c.every_min < WA_EVERY_MIN || c.every_min > WA_EVERY_MAX) return false;
  if (c.win_s     < WA_WIN_MIN   || c.win_s     > WA_WIN_MAX)   return false;
  if (c.grace_min < WA_GRACE_MIN || c.grace_min > WA_GRACE_MAX) return false;
  if (c.batt_pct  < WA_BATT_LO   || c.batt_pct  > WA_BATT_HI)   return false;
  if (c.nmon > WA_NMON) return false;
  if (c.fixed & ~WA_FIXED_MASK) return false;
  /* venster + minstens twee minuten uit moet in het interval passen */
  if ((uint32_t)c.win_s + WA_MIN_ASLEEP_S > (uint32_t)c.every_min * 60UL) return false;
  return true;
}

// --------------------------------------------------------------- de regel

/* De regel over de ingangen die gekozen zijn (`sel`). Zie de kop: Kleene. */
inline WaTri waEval(uint32_t sel, bool or_logic, const WaTri in[WA_NIN]) {
  int n = 0, nt = 0, nf = 0, nu = 0;
  for (int i = 0; i < WA_NIN; i++) {
    if (!((sel >> i) & 1u)) continue;
    n++;
    switch (in[i]) {
      case WA_T: nt++; break;
      case WA_F: nf++; break;
      default:   nu++; break;     // alles wat geen T of F is, is onbekend
    }
  }
  if (n == 0) return WA_U;        // lege regel: nooit waar, ook niet 'leeg = waar'
  if (or_logic) {
    if (nt) return WA_T;
    if (nu) return WA_U;
    return WA_F;
  }
  if (nf) return WA_F;
  if (nu) return WA_U;
  return WA_T;
}

// ------------------------------------------- van meting naar ingangswaarde

/* De wifi-verbinding. `in_window`: in een luistervenster krijgt de verbinding
 * eerst WA_STA_FAIR_MS om op te komen; daarvoor is 'niet verbonden' nog geen
 * oordeel. Zonder ingestelde SSID valt er niets te beoordelen (onbekend): een
 * node die nooit een netwerk had, mag daar niet 'netuitval' van afleiden. */
inline WaTri waWifiInput(bool configured, bool sta_up, bool in_window, uint32_t since_start_ms) {
  if (!configured) return WA_U;
  if (sta_up) return WA_F;
  if (in_window && since_start_ms < WA_STA_FAIR_MS) return WA_U;
  return WA_T;
}

/* PowerWatch. `st` = PwState: 0 opwarmen, 1 er wordt geladen, 2 geen lading. */
inline WaTri waPwInput(bool enabled, int st) {
  if (!enabled) return WA_U;
  if (st == 2) return WA_T;
  if (st == 1) return WA_F;
  return WA_U;
}

/* Accu onder de grens, met een beetje hysterese zodat een cel die precies op de
 * grens hangt niet elke meting van oordeel wisselt. `prev` = het vorige oordeel. */
inline WaTri waBattInput(bool known, uint8_t pct, uint8_t thr, WaTri prev) {
  if (!known) return WA_U;
  if (pct < thr) return WA_T;
  if (pct >= (uint8_t)(thr + WA_BATT_HYST) || prev != WA_T) return WA_F;
  return WA_T;
}

/* De gateway. Alleen te beoordelen met verbinding en een bekend adres, en pas na
 * minstens een meting sinds die verbinding er is. Eenmaal antwoord = F; pas na
 * WA_GW_FAILS keer stilte op rij = T. */
inline WaTri waGwInput(bool sta_up, bool have_gw, uint32_t probes, bool last_ok, uint32_t fails) {
  if (!sta_up || !have_gw || probes == 0) return WA_U;
  if (last_ok) return WA_F;
  if (fails >= WA_GW_FAILS) return WA_T;
  return WA_U;
}

/* Een IpMonitor-monitor. `fresh` = metingen sinds de verbinding er is (de
 * uitslag van voor de uitval telt niet). Eén mislukking is nog niets (U): de
 * aanroeper vraagt dan een tweede meting. Twee op rij, na de verbinding = T. */
inline WaTri waMonInput(bool ipm_on, bool exists, bool mon_on, bool sta_up,
                        uint32_t fresh, uint32_t fouten) {
  if (!ipm_on || !exists || !mon_on || !sta_up) return WA_U;
  if (fresh == 0) return WA_U;
  if (fouten == 0) return WA_F;
  if (fresh >= 2 && fouten >= 2) return WA_T;
  return WA_U;
}

// ------------------------------------------------------------ de toestand

enum WaPhase : uint8_t { WA_PH_IDLE = 0, WA_PH_WATCH = 1, WA_PH_SLEEP = 2, WA_PH_WINDOW = 3 };
enum WaAct   : uint8_t { WA_ACT_NONE = 0, WA_ACT_SLEEP = 1, WA_ACT_WAKE = 2 };

/* Waarom de laatste overgang gebeurde; voor de status. */
enum WaWhy : uint8_t {
  WA_WHY_NONE = 0, WA_WHY_RULE = 1, WA_WHY_SCHED = 2, WA_WHY_EDGE = 3,
  WA_WHY_MANUAL = 4, WA_WHY_BLOCK = 5, WA_WHY_NOW = 6, WA_WHY_TIMEOUT = 7, WA_WHY_FALSE = 8
};

struct WaState {
  uint8_t  phase;
  uint8_t  why;
  uint8_t  last_res;        // WaTri van de laatste toetsing
  bool     rts_valid;       // de regel is ononderbroken waar sinds rts
  uint32_t rts;
  bool     pend_valid;      // wachten op meldingen die nog moeten vertrekken
  uint32_t pend_since;
  uint32_t phase_since;
  uint32_t next_window;     // SLEEP: wanneer het volgende venster komt
  uint32_t win_start;
  uint32_t last_win_start;
  bool     had_window;
  bool     edge_pend;       // een ingang verbeterde terwijl het gat nog niet om was
  bool     prev_valid;
  uint8_t  prev_pw, prev_batt;
  bool     hold_valid;      // handmatig aangezet: regel telt niet tot hold_until
  uint32_t hold_until;
};

inline void waStateReset(WaState* s) {
  s->phase = WA_PH_IDLE; s->why = WA_WHY_NONE; s->last_res = WA_U;
  s->rts_valid = false; s->rts = 0; s->pend_valid = false; s->pend_since = 0;
  s->phase_since = 0; s->next_window = 0; s->win_start = 0; s->last_win_start = 0;
  s->had_window = false; s->edge_pend = false; s->prev_valid = false;
  s->prev_pw = WA_U; s->prev_batt = WA_U; s->hold_valid = false; s->hold_until = 0;
}

/* Wat de aanroeper ziet. */
struct WaObs {
  uint32_t now;           // millis()
  uint32_t uptime_ms;     // tijd sinds het opstarten (voor het startvenster)
  bool     inert;         // zuinige modus of veilige modus: niet van ons
  bool     blocked;       // geforceerd venster, firmware-upload, herstart gepland, FwUpdate bezig
  bool     wifi_on;       // de radio staat aan
  bool     alert_pending; // IpMonitor heeft nog meldingen te versturen en kan dat
  bool     window_now;    // 'netuitval nu': open een venster zodra dat kan
  WaTri    in[WA_NIN];    // wat de aanroeper gemeten heeft
};

inline bool waPassed(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

/* ----------------------------------------------------------------------------
 * De beslissing. Eén aanroep per waarneming; pas `s` aan en geeft terug wat de
 * hardware moet doen:
 *   WA_ACT_SLEEP  zet wifi uit (hotspot en client)
 *   WA_ACT_WAKE   zet wifi aan
 *   WA_ACT_NONE   niets
 * Aan wifi komt deze functie nooit zelf; dat doet de aanroeper, en zet daarna
 * obs.wifi_on goed.
 * --------------------------------------------------------------------------*/
inline WaAct waStep(const WaCfg& c, WaState& s, const WaObs& o) {
  const uint32_t sel = waSelMask(c);

  // ---- niet van toepassing: niets doen, maar wat wij uitzetten weer aan
  if (!c.on || o.inert || sel == 0) {
    uint8_t was = s.phase;
    waStateReset(&s);
    return (!o.wifi_on && (was == WA_PH_SLEEP || was == WA_PH_WINDOW)) ? WA_ACT_WAKE : WA_ACT_NONE;
  }

  if (s.phase == WA_PH_IDLE) {                      // net ingeschakeld
    waStateReset(&s);
    s.phase = WA_PH_WATCH;
    s.phase_since = o.now;
  }

  // ---- wat de aanroeper meet, met de beperkingen die bij wifi-uit horen
  WaTri in[WA_NIN];
  for (int i = 0; i < WA_NIN; i++) {
    in[i] = (o.in[i] == WA_T || o.in[i] == WA_F) ? o.in[i] : WA_U;
    if ((!o.wifi_on || s.phase == WA_PH_SLEEP) && !waMeasurableOff(i)) in[i] = WA_U;
  }

  // ---- iemand is met de node bezig: wifi aan, en de regel gaat opnieuw tellen
  if (o.blocked) {
    bool needwake = !o.wifi_on;
    if (s.phase == WA_PH_SLEEP || s.phase == WA_PH_WINDOW) {
      s.phase = WA_PH_WATCH; s.phase_since = o.now; s.why = WA_WHY_BLOCK;
    }
    s.rts_valid = false; s.pend_valid = false; s.edge_pend = false;
    return needwake ? WA_ACT_WAKE : WA_ACT_NONE;
  }

  const uint32_t wait_ms  = (uint32_t)c.wait_min * 60000UL;
  const uint32_t every_ms = (uint32_t)c.every_min * 60000UL;
  const uint32_t win_ms   = (uint32_t)c.win_s * 1000UL;

  switch (s.phase) {

  case WA_PH_WATCH: {
    if (!o.wifi_on) { s.rts_valid = false; return WA_ACT_NONE; }   // niet door ons uitgezet
    if (s.hold_valid) {
      if (waPassed(o.now, s.hold_until)) s.hold_valid = false;
      else { s.rts_valid = false; return WA_ACT_NONE; }
    }
    if (o.uptime_ms < (uint32_t)c.grace_min * 60000UL) { s.rts_valid = false; return WA_ACT_NONE; }

    WaTri r = waEval(sel, c.or_logic, in);
    s.last_res = r;
    if (r != WA_T) { s.rts_valid = false; s.pend_valid = false; return WA_ACT_NONE; }

    if (!s.rts_valid) { s.rts_valid = true; s.rts = o.now; }
    if ((uint32_t)(o.now - s.rts) < wait_ms) return WA_ACT_NONE;

    /* Lang genoeg waar. Maar eerst laten vertrekken wat nog in de wachtrij
     * van IpMonitor staat: die meldingen kunnen alleen zolang wifi aan is,
     * en 'de router is weg' is precies de melding die niemand mag missen. */
    if (o.alert_pending) {
      if (!s.pend_valid) { s.pend_valid = true; s.pend_since = o.now; }
      if ((uint32_t)(o.now - s.pend_since) < WA_PENDING_CAP_MS) return WA_ACT_NONE;
    }
    s.phase = WA_PH_SLEEP; s.phase_since = o.now; s.why = WA_WHY_RULE;
    s.next_window = o.now + every_ms;
    s.rts_valid = false; s.pend_valid = false;
    s.prev_valid = false; s.edge_pend = false;
    return WA_ACT_SLEEP;
  }

  case WA_PH_SLEEP: {
    if (o.wifi_on) {                    // iemand zette wifi aan (wifi ap/connect): dat wint
      s.phase = WA_PH_WATCH; s.phase_since = o.now; s.why = WA_WHY_MANUAL;
      s.hold_valid = true; s.hold_until = o.now + WA_MANUAL_HOLD_MS;
      s.rts_valid = false; s.edge_pend = false;
      return WA_ACT_NONE;
    }
    s.last_res = waEval(sel, c.or_logic, in);

    /* Een ingang die we nog kunnen zien en die niet langer 'waar' is: de lading
     * is terug, of de accu is opgeknapt. Dan is de vraag of het net er weer is,
     * en dat weet alleen een venster. */
    bool edge = false;
    if (s.prev_valid) {
      if (((sel >> WA_IN_PW)   & 1u) && s.prev_pw   == WA_T && in[WA_IN_PW]   != WA_T) edge = true;
      if (((sel >> WA_IN_BATT) & 1u) && s.prev_batt == WA_T && in[WA_IN_BATT] != WA_T) edge = true;
    }
    s.prev_pw = in[WA_IN_PW]; s.prev_batt = in[WA_IN_BATT]; s.prev_valid = true;
    if (edge) s.edge_pend = true;

    bool due = waPassed(o.now, s.next_window);
    bool gap_ok = !s.had_window || (uint32_t)(o.now - s.last_win_start) >= WA_TRIGGER_GAP_MS;
    uint8_t why = 0;
    if (due) why = WA_WHY_SCHED;
    else if (o.window_now) why = WA_WHY_NOW;
    else if (s.edge_pend && gap_ok) why = WA_WHY_EDGE;
    if (!why) return WA_ACT_NONE;

    s.phase = WA_PH_WINDOW; s.phase_since = o.now; s.why = why;
    s.win_start = o.now; s.last_win_start = o.now; s.had_window = true;
    s.edge_pend = false; s.prev_valid = false; s.rts_valid = false;
    return WA_ACT_WAKE;
  }

  case WA_PH_WINDOW: {
    if (!o.wifi_on) {                   // iets anders legde hem uit; plan gewoon het volgende venster
      s.phase = WA_PH_SLEEP; s.phase_since = o.now;
      s.next_window = o.now + every_ms; s.prev_valid = false;
      return WA_ACT_NONE;
    }
    WaTri r = waEval(sel, c.or_logic, in);
    s.last_res = r;
    uint32_t el = (uint32_t)(o.now - s.win_start);

    if (r == WA_T) {
      if (o.alert_pending && el < win_ms + WA_PENDING_CAP_MS) return WA_ACT_NONE;   // eerst melden
      s.phase = WA_PH_SLEEP; s.phase_since = o.now; s.why = WA_WHY_RULE;
      s.next_window = o.now + every_ms; s.prev_valid = false; s.edge_pend = false;
      return WA_ACT_SLEEP;
    }
    if (r == WA_F) {                    // het net is terug: wifi blijft aan, normaal gedrag
      s.phase = WA_PH_WATCH; s.phase_since = o.now; s.why = WA_WHY_FALSE;
      s.rts_valid = false; s.pend_valid = false;
      return WA_ACT_NONE;
    }
    if (el >= win_ms) {                 // onbekend na afloop van het venster: twijfel = aan
      s.phase = WA_PH_WATCH; s.phase_since = o.now; s.why = WA_WHY_TIMEOUT;
      s.rts_valid = false; s.pend_valid = false;
      return WA_ACT_NONE;
    }
    return WA_ACT_NONE;
  }

  default:
    break;
  }
  /* Onbekende toestand (kan niet): twijfel = aan, begin opnieuw. */
  waStateReset(&s);
  return o.wifi_on ? WA_ACT_NONE : WA_ACT_WAKE;
}
