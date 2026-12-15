#!/usr/bin/env python3
"""Statische controle op de CSRF-bescherming in MeshManagerNet.cpp:
  1. elke POST-route (HTTP_POST) is bekend en gaat via requirePost()
  2. geen enkele POST-handler gebruikt nog kale requireAuth()
  3. de uploads (/api/fw, /api/restore) controleren in hun body-handler, bij het eerste stuk
  4. requirePost() zelf: auth eerst, dan de header, en bij ontbreken 403
Dit draait de firmware niet; het bewaakt dat niemand later een POST-route toevoegt die om
de controle heen gaat."""
import re, sys
S = sys.argv[1]
src = open(S, encoding='utf-8').read()
bad = 0
def fail(m):
    global bad; bad += 1; print('FOUT:', m)

# 1. alle POST-registraties
routes = re.findall(r'_server\.on\("([^"]+)",\s*HTTP_POST,\s*([A-Za-z_]\w*|\[\]\()', src)
paden = sorted(set(r[0] for r in routes))
verwacht = sorted(['/api/wifi','/api/power','/api/mqtt','/api/settings','/api/mon','/api/restore','/api/wol','/api/filter',
                   '/api/cfg','/api/moncfg','/api/fw','/api/fw/rollback','/api/netuitval','/api/fwcheck','/api/ipmon','/api/pw','/api/ntp'])
if paden != verwacht:
    fail('POST-routes wijken af van API-GUI.md: extra %s, ontbreekt %s' % (sorted(set(paden)-set(verwacht)), sorted(set(verwacht)-set(paden))))

def functie(naam):
    m = re.search(r'^static void %s\(AsyncWebServerRequest \*req\) \{\n(.*?)^\}' % naam, src, re.S | re.M)
    return m.group(1) if m else None

for pad, h in routes:
    if h.startswith('['): continue            # lambda's hieronder
    if pad in ('/api/fw',): continue          # fwDone/fwBody hieronder
    body = functie(h)
    if body is None: fail('handler %s van %s niet gevonden' % (h, pad)); continue
    eerste = body.strip().split('\n')[0].strip()
    if eerste != 'if (!requirePost(req)) return;':
        fail('%s (%s): eerste statement is "%s", niet requirePost' % (h, pad, eerste))
    if 'requireAuth(req)' in body:
        fail('%s (%s) gebruikt nog requireAuth(req)' % (h, pad))

# 2. lambda-handlers: fwcheck en restore
m = re.search(r'_server\.on\("/api/fwcheck", HTTP_POST, \[\]\(AsyncWebServerRequest \*req\) \{\n\s*(.*)', src)
if not m or 'requirePost(req)' not in m.group(1): fail('POST /api/fwcheck: eerste regel is geen requirePost')
r = re.search(r'_server\.on\("/api/restore", HTTP_POST,(.*?)\n    \}\);', src, re.S)
if not r: fail('restore-registratie niet gevonden')
else:
    t = r.group(1)
    ik = t.index('static File up;')
    voor, na = t[:ik], t[ik:]
    if 'requirePost(req)' not in voor: fail('restore: afrondende handler controleert niet zelf')
    if 'if (!requirePost(req)) return;' not in voor: fail('restore: afrondende handler stopt niet bij ontbrekende header')
    try:
        i0 = na.index('if (index == 0) {'); i_req = na.index('restore_denied = !requirePost(req);')
        i_ret = na.index('if (restore_denied) return;'); i_open = na.index('_fs->open(RESTORE_FILE')
        if not (i0 < i_req < i_ret < i_open): fail('restore: de controle (met return bij weigering) staat niet VOOR het openen van het herstelbestand')
    except ValueError:
        fail('restore: de body-handler heeft de verwachte controle niet')
# 3. firmware-upload
fb = re.search(r'static void fwBody\(.*?\n\}\n', src, re.S)
if not fb: fail('fwBody niet gevonden')
else:
    t = fb.group(0)
    if 'requirePost(req)' not in t: fail('fwBody: geen requirePost')
    else:
        if t.index('requirePost(req)') > t.index('Update.begin('): fail('fwBody: controle komt NA Update.begin')
        if t.index('requirePost(req)') > t.index('hasParam("sha256")'): fail('fwBody: controle komt na het lezen van parameters')
    if 'requireAuth(req)' in t: fail('fwBody gebruikt nog requireAuth')
fd = re.search(r'static void fwDone\(.*?\n\}\n', src, re.S)
if not fd or 'requirePost(req)' not in fd.group(0): fail('fwDone: geen requirePost in de "geen body"-tak')

# 4. requirePost zelf
rp = re.search(r'static bool requirePost\(AsyncWebServerRequest \*req\) \{(.*?)\n\}', src, re.S)
if not rp: fail('requirePost niet gevonden')
else:
    t = rp.group(1)
    if not (t.index('requireAuth(req)') < t.index('csrfOk(req)') < t.index('403')): fail('requirePost: volgorde auth -> header -> 403 klopt niet')
c = re.search(r'static bool csrfOk\(.*?\n\}', src, re.S)
if not c or 'X-MM' not in c.group(0) or '"1"' not in c.group(0): fail('csrfOk controleert X-MM: 1 niet')
if '"msg\\":\\"Verzoek geweigerd' not in src: fail('403-tekst ontbreekt')
# 5. de OTA-bibliotheek is de enige POST zonder
print('%d POST-registraties gecontroleerd, %d fout' % (len(routes), bad))
sys.exit(1 if bad else 0)
