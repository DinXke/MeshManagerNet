# API-GUI -- het contract tussen de MeshManager-firmware en de beheerpagina

Versie van dit contract: **2.19.0** (aanvulling NTP: zie 1.8, 1.9 en het veld `klok` in 1.1). Dit bestand is de bron van waarheid voor de pagina-agent. Wat hier
staat wordt gebouwd; wat hier niet staat bestaat niet. Wijzigingen na oplevering worden in het verslag gemeld.

## 0. Afspraken voor ALLE routes

* **Auth**: HTTP Basic (de console-login van de node). Zonder of met een fout wachtwoord: `401` met
  `WWW-Authenticate` (de browser vraagt zelf om het wachtwoord). Geldt voor elke route hieronder.
* **CSRF (nieuw, alleen POST)**: elke POST-route eist de header `X-MM: 1`. Ontbreekt hij of heeft hij een andere
  waarde: HTTP **403** met
  `{"ok":0,"msg":"Verzoek geweigerd: de header X-MM: 1 ontbreekt (CSRF-bescherming)."}`.
  De controle komt NA de auth (zonder login blijft het 401) en gebeurt **voordat** er iets wordt gelezen,
  geschreven of uitgevoerd -- ook bij uploads (`/api/fw`, `/api/restore`: voor de eerste byte naar flash).
  Uitzondering: `POST /update` (de OTA-pagina van AsyncElegantOTA, een bibliotheek) -- die heeft de header niet.
  GET-routes hebben de header niet nodig en wijzigen nooit iets.
  De pagina moet dus op **elke** `fetch(..., {method:'POST'})` meesturen: `headers:{'X-MM':'1'}`. Bij een
  `FormData`/`URLSearchParams`-body zet de browser zelf de Content-Type; zet die niet met de hand.
* **Antwoorden** zijn `application/json; charset=utf-8`. Alle tekst erin (namen, hosts, waarden van apparaten,
  foutmeldingen) is geschermd met `jsonEsc()` (`"` `\` en stuurtekens; ongeldige UTF-8 wordt weggelaten).
  Geldige UTF-8 (ä, é, emoji) komt ongewijzigd terug.
* **Vaste buffers**: past een lijst niet, dan wordt hij **afgekapt op een heel element** en staat er
  `"trunc":1` in het antwoord (nooit een half object; nooit kapotte JSON). Zonder `trunc` is de lijst compleet.
* **Geen blokkerende aanroepen**: elke route antwoordt meteen. Wat tijd kost (een ping, een GitHub-controle)
  wordt in de wachtrij gezet; de uitslag staat later in de GET.
* **Tijd**: `age`/`ago`/`since` zijn seconden (tenzij de naam `min` bevat). De node heeft niet altijd een
  geldige klok; velden met `t` (epoch-seconden) zijn `0` als de klok niet bekend is. Gebruik `age`.
* **Commando-routes** (`POST` met `cmd=`) gebruiken dezelfde parser als de mesh-CLI/DM/seriele console.
  Antwoord: `{"ok":1|0,"msg":"..."}`; `ok` is 0 als de tekst met `Err` begint. HTTP-status is dan toch 200
  (de node begreep de vraag; het commando faalde). Een commando van 190 tekens of meer: `400`.

---

## 1. NIEUWE routes

### 1.1 `GET /api/overzicht` -- de landingstab in een verzoek

Bedoeld voor Status. Klein en vast (< 2,2 kB). Het oordeel wordt in de **firmware** bepaald.

```json
{"v":1,
 "oordeel":"storing",
 "red":[{"c":"geen_lading","e":3},{"c":"monitor_weg","e":3,"n":1},{"c":"update","e":2,"s":"2.20.0"}],
 "name":"DinX-Dak","ver":"2.19.0","env":"heltec_v4_repeater_meshmanager","safe":0,
 "up":86400,"heap":123456,
 "wifi":{"st":"ok","ssid":"MijnNet","rssi":-61,"ip":"192.168.1.50"},
 "bat":{"known":1,"mv":4012,"pct":93},
 "pw":{"on":1,"st":2,"since":5400},
 "mode":2,
 "na":{"on":1,"ph":1,"inert":0},
 "ipm":{"on":1,"n":3,"down":1},
 "nb":9,
 "upd":{"new":1,"ver":"2.20.0"},
 "klok":{"ok":1,"src":"ntp","d":3,"ago":600},
 "meld":[ ...tot 5 alerts, zelfde vorm als /api/alerts, nieuwste eerst... ],
 "trunc":0}
```

| veld | type | betekenis |
|---|---|---|
| `oordeel` | string | `ok` \| `aandacht` \| `storing`. (`geen_verbinding` bestaat alleen in de pagina: het is wat de pagina toont als dit verzoek zelf mislukt. De node zegt het nooit.) |
| `red[]` | array | alle redenen die meetellen, **zwaarste eerst**, max. 10. `c` = redencode (hieronder), `e` = ernst 3 (storing) of 2 (aandacht), optioneel `n` (getal) of `s` (tekst) als parameter |
| `name` | string | nodenaam |
| `ver`, `env` | string | firmwareversie en build-omgeving |
| `safe` | 0/1 | veilige modus |
| `up` | getal | uptime in seconden |
| `heap` | getal | vrij geheugen in bytes |
| `wifi.st` | string | `ok` (verbonden) \| `ap` (eigen hotspot, thuisnetwerk niet bereikt) \| `try` (verbinden) \| `off` (wifi uit: zuinig/netuitval) |
| `wifi.ssid` | string | het netwerk waarop we zitten, of de eigen hotspot |
| `wifi.rssi` | getal | dBm |
| `bat` | object | `known` 0/1, `mv` millivolt, `pct` percentage (BrownOut-curve) |
| `pw` | object | PowerWatch: `on` 0/1, `st` 0 opwarmen \| 1 er wordt geladen \| 2 **geen lading**, `since` seconden in deze toestand |
| `mode` | 0/1/2 | energiemodus: 0 altijd bereikbaar, 1 zuinig, 2 netuitval (zelfde als `/api/status` `pwr.mode`) |
| `na` | object | netuitval: `on` 0/1, `ph` 0 niet actief \| 1 wacht op regel \| 2 wifi uit \| 3 luistervenster, `inert` 0 \| 1 zuinige modus \| 2 veilige modus |
| `ipm` | object | IP-bewaking: `on` 0/1, `n` aantal ingesteld, `down` aantal weg |
| `nb` | getal | aantal gehoorde buren |
| `upd` | object | `new` 0/1: er ligt een nieuwere firmware klaar (afkomstig van de GitHub-controle, kan dus veroudering tonen: zie `/api/fwcheck`); `ver` die versie |
| `klok` | object | de klok (**nieuw, aanvulling**): `ok` 0/1 = onze klok is gezet (plausibel: na 1 juni 2026), `src` `ntp` \| `site` \| `none` = wie hem het laatst met de tijd vergeleken heeft (sinds de start; `none` = nog niemand), `d` het verschil van die vergelijking in seconden (positief = wij liepen achter; 0 als `src` `none`), `ago` seconden sinds die vergelijking, -1 = nog niet sinds de start |
| `meld[]` | array | de laatste (max.) 5 meldingen, vorm zie 1.4 |

**Regels van het oordeel** (vast, in `Overzicht.h`, gedekt door een host-test):

| Code | Ernst | Voorwaarde |
|---|---|---|
| `veilige_modus` | 3 storing | de node draait in veilige modus |
| `geen_lading` | 3 | PowerWatch aan en toestand "geen lading" (`pw.st==2`) |
| `monitor_weg` | 3 | IP-bewaking aan en minstens een monitor weg (`n` = aantal) |
| `wifi_weg` | 3 | wifi staat aan, er is een SSID ingesteld en we zijn meer dan 60 s niet met dat netwerk verbonden (`wifi.st` is `ap` of `try`) |
| `accu_kritiek` | 3 | accu bekend en < 20 % (`n` = pct) |
| `update` | 2 aandacht | `upd.new==1` (`s` = versie) |
| `accu_laag` | 2 | accu bekend en < 40 % (en niet al kritiek; `n` = pct) |
| `modus_zuinig` | 2 | energiemodus zuinig (`mode==1`) |
| `modus_netuitval` | 2 | netuitval actief en niet `inert` (`mode==2`) |
| `mqtt_weg` | 2 | MQTT aan, broker ingesteld, geen verbinding |
| `klok_niet_gezet` | 2 | onze klok is nooit gezet (`klok.ok==0`); geldt ook als wifi uit staat: dit is een feit, geen onbekende |
| `klok_niet_gesynchroniseerd` | 2 | wifi staat aan en de klok is meer dan 3 dagen niet met een bron vergeleken (`n` = dagen). Is er sinds de start nog niet vergeleken, dan telt de uptime. Met wifi uit (zuinig/netuitval) nooit |

`oordeel` = `storing` als er een reden met ernst 3 is, anders `aandacht` als er een met ernst 2 is, anders `ok`.
Onbekend is nooit een reden (een accu zonder meting telt niet als "laag").

### 1.2 `GET /api/ipmon` -- IP-monitors, alles voor een bewerkscherm

Hergebruikt `ipm_summary_json()` voor het globale deel en voegt per monitor de bewerkvelden toe.
Tot 16 monitors; buffer ~6 kB, afgekapt op een heel element (`trunc`).

```json
{"on":1,"n":2,"down":1,"fails":3,"alerts":4,"undeliv":0,
 "dst":"contact+kanaal","dm":"aabbccddeeff","chan":"MeshKanaal",
 "max":16,"disarmed":0,
 "mon":[
  {"i":1,"n":"router","h":"192.168.1.1","k":0,"en":1,"st":1,"f":0,"rtt":3,"iv":60,
   "ok":120,"bad":0,"ago":12,"val":"","d":0,"cs":0,"oid":"","sv":2},
  {"i":2,"n":"nas","h":"192.168.1.20","k":1,"en":1,"st":2,"f":5,"rtt":0,"iv":300,
   "ok":10,"bad":6,"ago":900,"val":"geen snmp-antwoord","d":4,"cs":1,"oid":"1.3.6.1.2.1.1.3.0","sv":2}
 ],
 "trunc":0}
```

Globaal: `on` bewaking aan (0 ook in veilige modus), `n` aantal, `down` aantal weg, `fails` drempel (mislukkingen op
rij voor "weg"), `alerts` verstuurde meldingen sinds boot, `undeliv` meldingen die nergens heen konden,
`dst` globale bestemming als tekst (`contact`, `kanaal`, `contact+kanaal` of `nergens`), `dm` hex-prefix van het
contact ("" = geen), `chan` label van het kanaal ("" = geen), `max` 16, `disarmed` 1 = geladen maar bewaking
staat uit door de veilige modus.

Per monitor: `i` volgnummer 1..n (zoals `ipmon list`), `n` naam, `h` host, `k` 0 ping \| 1 SNMP,
`en` 0/1, `st` 0 onbekend \| 1 op \| 2 weg, `f` mislukkingen op rij, `rtt` ms (0 = nog geen antwoord), `iv` interval in seconden
(10..86400), `ok`/`bad` tellers, `ago` seconden sinds het laatste geslaagde antwoord (0 als nooit),
`val` laatste SNMP-waarde of de reden van de laatste storing, `d` bestemming: 0 globaal \| 1 contact \| 2 kanaal \|
3 beide \| 4 nergens, `oid` (SNMP, anders ""), `sv` SNMP-versie 1 of 2 (2 = v2c), **`cs` community ingesteld 0/1**.
**De community komt nooit terug** (klare tekst op een node met Basic-auth: alleen schrijven, nooit lezen).

### 1.3 `POST /api/ipmon` -- IP-monitors wijzigen

Form-veld `cmd` = het argument van het `ipmon`-commando (alles NA het woord `ipmon`). Voorbeelden:

| `cmd` | doet |
|---|---|
| `add router 192.168.1.1` | monitor toevoegen (ping) |
| `del router` | wissen (op naam of volgnummer) |
| `on` / `off` | bewaking aan/uit |
| `test router` | zet hem vooraan de rij; uitslag even later in `GET /api/ipmon` |
| `snmp nas public 1.3.6.1.2.1.1.3.0 v2c` | SNMP instellen (de community staat hier alleen als schrijfwaarde) |
| `interval router 120` | meetinterval in s |
| `fails 3` | drempel |
| `contact aabbccddeeff` / `contact uit` | DM-bestemming (moet een node zijn die op de repeater is ingelogd) |
| `kanaal #naam` / `kanaal uit` | kanaalbestemming |
| `via [naam] contact\|kanaal\|beide\|nergens` | bestemming globaal of per monitor |
| `proef` | testmelding naar de ingestelde bestemming(en). **Gaat in de wachtrij**: de melding vertrekt een moment later uit de hoofdlus (een bericht de lucht in sturen hoort niet op de webservertaak); het antwoord zegt dat. Of ze aankwam staat daarna in `GET /api/alerts` (`n:"proef"`, `via`). |
| `reset` | alles wissen |

Antwoord: `{"ok":1,"msg":"OK - ..."}` (of `ok:0` met `Err - ...`). Antwoorden zijn <= 155 tekens.
Het commando schrijft zelf niets naar flash: dat gebeurt uitgesteld door de hoofdlus.

### 1.4 `GET /api/alerts` -- de laatste meldingen (RAM, geen flash)

De laatste **20** meldingen uit een ringbuffer in RAM (gaat weg bij een herstart; nooit een flashschrijfactie).
Nieuwste eerst.

```json
{"n":3,"max":20,"trunc":0,
 "alerts":[
  {"id":57,"age":42,"t":1766000000,"src":"ipmon","n":"nas","tx":"nas (192.168.1.20) antwoordt niet - 3x op rij (geen snmp-antwoord)","ok":0,"via":"beide"},
  {"id":56,"age":900,"t":0,"src":"power","n":"voeding","tx":"Geen lading meer ...","ok":0,"via":"dm"},
  {"id":55,"age":4000,"t":0,"src":"netuitval","n":"netuitval","tx":"WiFi uit: het netwerk is weg","ok":0,"via":"geen"}
 ]}
```

`id` oplopend teller sinds boot (om verversingen te herkennen), `age` seconden geleden, `t` epoch of 0,
`src` `ipmon` \| `power` \| `netuitval`, `n` naam (monitor, `voeding`, `netuitval`), `tx` de tekst zoals verzonden,
`ok` 0 = storing/melding, 1 = **hersteld** (de weer-in-orde-melding), `via` waarlangs hij de deur uit ging:
`dm`, `kanaal`, `beide`, `niet` (probeerde te versturen, nergens heen gelukt) of `geen` (alleen gelogd; zo bij
`netuitval`, dat is een lokale gebeurtenis zonder bestemming).
`ipmon` en `power` loggen ook meldingen die door `proef`/`test` gaan. Netuitval logt alleen de overgangen
"wifi uit" en "wifi weer aan", niet elk luistervenster.

### 1.5 `GET /api/contacts` -- gehoorde nodes voor een contactkiezer

Hergebruikt de bestaande verzamelweg van "Gehoorde repeaters" (buren + advert-cache; geen tweede lijst).
Eerst wat deze run gehoord is, dan wat alleen uit de advert-cache bekend is. Max. 40 rijen (`trunc`).

```json
{"n":2,"trunc":0,"c":[
  {"k":"aabbccddeeff","n":"JessaZH","t":2,"min":3,"live":1},
  {"k":"112233445566","n":"","t":0,"min":-1,"live":0}
]}
```

`k` de eerste **12 hextekens** (6 bytes) van de publieke sleutel: de vorm die `ipmon contact` en `power naar` slikken,
`n` naam ("" = onbekend), `t` soort 0 onbekend \| 1 chat \| 2 repeater \| 3 room \| 4 sensor, `min` minuten geleden gehoord
(-1 = onbekend), `live` 1 = deze run gehoord, 0 = alleen uit de cache.
**Let op**: een melding per DM kan alleen naar een node die op deze repeater is ingelogd (in de ACL). De node
heeft geen route die de ACL toont; of een melding aankwam, zie `via` in `/api/alerts` en `proef`.

### 1.6 `GET /api/pw` -- voedingsbewaking (PowerWatch)

```json
{"pw":{"on":1,"st":1,"mv":4012,"ref":4050,"trig":3990,"slope":-3,"since":5400,"events":0,"why":"",
       "drop":60,"rise":40,"min":0,"slim":0,"hold":5,"rep":2,"dest":1,"chan":0,
       "dm":0,"ch":0,"fail":0},
 "dests":["aabbccddeeff"],
 "chan":{"on":0,"label":""},
 "hist":[4012,4011],"histmin":15}
```

`pw` is exact de vorm van de statistiek-JSON (`pw_fill_json`): `st` 0 opwarmen \| 1 laden \| 2 geen lading, `mv`
werkspanning, `ref` geleerde referentie (0 = nog niet), `trig` spanning waaronder het alarm afgaat (0 = n.v.t.),
`slope` mV per uur, `since` s in deze toestand, `events` aantal keren dat de voeding wegviel sinds boot,
`why` welke drempel het laatst aansloeg, `drop`/`rise`/`min`/`slim`/`hold`/`rep` de drempels
(mV daling, mV stijging, ondergrens mV (0 = uit), mV/u helling (0 = uit), minuten wachttijd, herhalingen),
`dest` aantal contacten, `chan` 0/1 kanaal aan, `dm`/`ch`/`fail` verzonden via DM / kanaal / mislukt.
Daarbij: `dests` de hex-prefixen van de contactbestemmingen zoals ingesteld (max. 4, 6 tot 8 bytes = 12 tot 16 hextekens; geef aan `power naar` dezelfde tekens), `chan.label` (geschermd), `hist` de laatste
kwartierwaarden (mV, oud -> nieuw, max. 24), `histmin` minuten per waarde (15).

### 1.7 `POST /api/pw` -- voedingsbewaking instellen

Form-veld `cmd` = het argument van het `power`-commando (alles NA het woord `power`; leeg = status). Voorbeelden:
`val 60`, `terug 40`, `min 3300`, `min uit`, `helling uit`, `hold 5`, `herhaal 2`, `naar aabbccddeeff`, `naar uit`,
`kanaal #naam`, `kanaal uit`, `on`, `uit`, `ijk` (herleren), `test` (testalarm), `nu`, `verloop`.
Antwoord `{"ok":1|0,"msg":"..."}`. `ijk` en `test` zijn gevolgrijk (herleren onderdrukt het alarm tot klaar;
`test` verstuurt echt een bericht): laat de pagina vragen. **`test` gaat in de wachtrij** (net als `ipmon proef`):
het antwoord zegt `OK - testalarm staat klaar ...` en het bericht vertrekt een moment later uit de hoofdlus;
de uitslag staat in `GET /api/alerts` (`n:"voeding"`). Een instelling (`val`, `terug`, ...) werkt direct, maar wordt
door de hoofdlus naar flash geschreven (via de brownout-poort), niet op de webtaak; de GET toont de nieuwe waarde meteen.

---

### 1.8 `GET /api/ntp` -- de klok via SNTP: instelling en toestand

```json
{"on":1,"srv":"pool.ntp.org","iv":24,"gw":0,"st":3,"fails":0,"next":86100,
 "clk":{"ok":1,"now":1781000000},
 "last":{"kind":1,"ago":300,"code":1,"res":"klok bijgezet","delta":312,"okago":300},
 "n":{"set":2,"eq":5,"ahead":0,"bad":0,"fail":1}}
```

| veld | betekenis |
|---|---|
| `on` | NTP aan (standaard 1) |
| `srv` | de server (IP of hostnaam; standaard `pool.ntp.org`), geschermd |
| `iv` | interval in uren, 0 = alleen na het verbinden (1..168) |
| `gw` | 1 = de gateway van de wifi als tweede server als de eerste niets geeft |
| `st` | 0 uit, 1 wacht op wifi, 2 poging bezig, 3 rust |
| `fails` | mislukte pogingen in de huidige reeks (max. 3 zichtbaar; de 4e sluit de reeks) |
| `next` | seconden tot de volgende poging; 0 = zodra mogelijk; -1 = geen gepland (uit, of interval 0 en al gelukt) |
| `clk` | `ok` onze klok is gezet; `now` de klok in epoch-seconden (0 als `ok` 0) |
| `last.kind` | 0 nog geen poging sinds de start, 1 er kwam een bruikbaar antwoord (zie `code`), 2 mislukt |
| `last.code` | bij kind 1 een klokuitslag: 0 klok stond niet, nu gezet \| 1 bijgezet \| 2 stond al gelijk (verschil < 5 s) \| 3 **onze klok loopt voor, niet teruggezet** \| 4 tijd buiten het toegestane venster \| 5 geen klok. Bij kind 2: 101 naam niet op te lossen \| 102 time-out \| 103 antwoord afgewezen (kiss-of-death, onsynchroon, ...) \| 104 geen socket \| 105 geen gateway bekend |
| `last.res` | dezelfde uitslag als tekst (Nederlands, geschermd) |
| `last.delta` | verschil in seconden bij kind 1 (positief = wij liepen achter) |
| `last.okago` | seconden sinds de laatste bruikbare uitwisseling, -1 = nooit sinds de start |
| `n` | tellers sinds de start, **apart van de site-tijd**: `set` gezet, `eq` gelijk, `ahead` onze klok liep voor, `bad` buiten het venster, `fail` geen antwoord |

**De klok gaat nooit terug.** NTP gaat door dezelfde klokregel als de site-tijd; een tijd die niet strikt vooruit loopt
wordt niet gebruikt (`ahead`). Een tijd van de site telt NIET in deze tellers (die staan in `wifi clock`).
NTP draait alleen terwijl wifi aan staat; in de netuitval-modus (WifiAuto) rekt hij nooit een luistervenster op en
is een poging die door het uitgaan van wifi wordt afgebroken geen mislukking.

### 1.9 `POST /api/ntp` -- NTP instellen

Form-veld `cmd` = het argument van het `ntp`-commando (alles NA het woord `ntp`; leeg = status):

| `cmd` | doet |
|---|---|
| `nu` | zet direct een poging klaar (niet blokkerend); alleen als NTP aan is en wifi verbonden. De uitslag staat even later in `GET /api/ntp` |
| `server <naam\|ip>` | server (letters, cijfers, `.` en `-`, max. 39 tekens; een IP op het LAN mag ook, werkt zonder internet). `server standaard` = `pool.ntp.org` |
| `interval <uren>` | 0..168; 0 = alleen na het verbinden |
| `gateway aan\|uit` | de gateway als tweede server |
| `aan` / `uit` | NTP aan/uit; uit laat de klok zoals hij is |

Antwoord `{"ok":1|0,"msg":"..."}` (<= 154 tekens). De instelling wordt uitgesteld bewaard (`/ntp.json`, via de brownout-poort).

## 2. LIJST VAN ALLE POST-ROUTES (elk eist `X-MM: 1`, behalve `/update`)

Allemaal achter Basic-auth. Bestaande antwoordvormen blijven **ongewijzigd** (de pagina leest ze al); alleen
de CSRF-controle is erbij gekomen. Foutstatus bij ontbrekende header: 403 (zie 0).

| # | Route | Body / velden | Antwoord (ongewijzigd) |
|---|---|---|---|
| 1 | `POST /api/wifi` | `ssid`, `pass` (leeg = laten), `ap_pass` (>= 8 tekens, leeg = laten) | `{"ok":1}` |
| 2 | `POST /api/power` | `mode` 0\|1, `window` 30..3600, `sleep` (aanwezig = aan), `rules` ("pct:secs,...") | `{"ok":1}` |
| 3 | `POST /api/mqtt` | `host`, `port`, `user`, `pass` (leeg = laten), `prefix`, `enabled`, `rx` | `{"ok":1}` |
| 4 | `POST /api/settings` | `iv` (min, 5..65535), `now` | `{"ok":1}` of `{"ok":0,"err":"range"}` |
| 5 | `POST /api/mon` | `act` = `iv` (`secs`), `poll`, `add` (`key`,`name`), `del`, `pass` (`key`,`pass`), `en` (`key`,`on`) | `{"ok":1}` / `{"ok":0,"err":"busy\|range\|key\|act"}` |
| 6 | `POST /api/restore` | multipart, veld `f` (een `.mcb`-back-up) | `{"ok":1\|0,"msg":"..."}`; bij `ok:1` volgt een herstart |
| 7 | `POST /api/wol` | `mac`, `send` | `{...}` (zie WoL) |
| 8 | `POST /api/filter` | `cmd` (argument van `filter`) | `{"ok":..,...}` |
| 9 | `POST /api/cfg` | `key`, `value` | `{"ok":..,"key":..,"applied":..,"exact":..}` / 400 |
| 10 | `POST /api/moncfg` | `key`, `param`, `value` | 202 `{...}` / 400 / 409 |
| 11 | `POST /api/fw` | **ruwe body** = het firmwarebeeld; query `sha256` (64 hex), `size`, `ver` | `{"ok":..,"step":..,"msg":..,...}`; bij `ok:1` volgt een herstart |
| 12 | `POST /api/fw/rollback` | (geen) | `{"ok":..,...}` 200 of 409 |
| 13 | `POST /api/netuitval` | `cmd` = een of meer `netuitval ...`-commando's, een per regel | `{"ok":1\|0,"msg":"..."}` |
| 14 | `POST /api/fwcheck` | `cmd` (argument van `fwcheck`) | `{"msg":"..."}` |
| 15 | `POST /api/ipmon` | `cmd` (argument van `ipmon`) | `{"ok":1\|0,"msg":"..."}` **nieuw** |
| 16 | `POST /api/pw` | `cmd` (argument van `power`) | `{"ok":1\|0,"msg":"..."}` **nieuw** |
| 17 | `POST /api/ntp` | `cmd` (argument van `ntp`) | `{"ok":1\|0,"msg":"..."}` **nieuw (NTP)** |
| -- | `POST /update` | OTA-upload van AsyncElegantOTA | **geen** `X-MM`-eis (bibliotheek); wel Basic-auth |

Voor `POST /api/fw` en `POST /api/restore`: de header wordt gecontroleerd **in de body-handler, bij het eerste
stuk, voordat er iets naar flash gaat**. Ontbreekt hij: 403, er wordt niets geschreven en niets teruggezet.
(Aanvullend gedicht: een `POST /api/restore` zonder multipart-body liep vroeger zonder auth door naar het
terugzetten van een eerder geplaatst bestand; nu controleert ook het afrondende handler auth en header.)

## 3. GET-routes die al bestonden (ongewijzigd, de pagina mag ze blijven lezen)

`/` (de pagina), `/api/status`, `/api/mesh`, `/api/mon`, `/api/backup` (downloadt de sleutels!), `/api/wol`,
`/api/filter`, `/api/cfg`, `/api/moncfg`, `/api/fw`, `/api/fwcheck`, `/api/netuitval`.
Nieuw: `/api/overzicht`, `/api/ipmon`, `/api/alerts`, `/api/contacts`, `/api/pw`, `/api/ntp`.

## 3b. Let op bij het invoeren

* **De OUDE pagina stuurt `X-MM` niet.** Een node met deze firmware en de oude `PAGE[]` kan niets meer opslaan
  (alle POSTs geven 403). De nieuwe pagina moet in dezelfde release zitten. Voor een noodgeval of een script dat de
  header niet kent: bouw met `-D MM_REQUIRE_CSRF=0` (dan is de controle uit; de rest blijft).
* `GET`-routes en `/update` zijn ongewijzigd bereikbaar zonder de header.
* Scripts/curl op POST-routes: `curl -u gebruiker:wachtwoord -H "X-MM: 1" -d "cmd=..." http://node/api/ipmon`.

## 4. Alleen-lezen-garanties

`GET /api/alerts`, `/api/overzicht`, `/api/contacts`, `/api/ipmon`, `/api/pw` schrijven nooit naar flash en
wijzigen geen toestand. De meldingenring zit uitsluitend in RAM (`AlertLog.cpp` kent geen bestandssysteem).
