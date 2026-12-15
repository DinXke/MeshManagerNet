#!/usr/bin/env python3
"""Leest elk /tmp/wa_json/*.json als STRIKTE JSON (geldige UTF-8, geen ruwe stuurtekens in strings,
haakjes in balans) en controleert een paar vormregels per soort antwoord."""
import json, glob, sys
bad = 0
n = 0
for p in sorted(glob.glob('/tmp/wa_json/*.json')):
    raw = open(p, 'rb').read()
    n += 1
    try:
        txt = raw.decode('utf-8')                 # strikt: ongeldige UTF-8 geeft een fout
        d = json.loads(txt, strict=True)          # strict: ruwe stuurtekens in strings geven een fout
    except Exception as e:
        print('ONGELDIG', p, e); bad += 1; continue
    name = p.split('/')[-1]
    if name.startswith('alerts'):
        ok = isinstance(d.get('alerts'), list) and d.get('n') == len(d['alerts']) and 'trunc' in d
        ok = ok and all(set(['id', 'age', 't', 'src', 'n', 'tx', 'ok', 'via']) <= set(a) for a in d['alerts'])
        ok = ok and all(a['src'] in ('ipmon', 'power', 'netuitval') and a['via'] in ('dm', 'kanaal', 'beide', 'niet', 'geen') and a['ok'] in (0, 1) for a in d['alerts'])
        ids = [a['id'] for a in d['alerts']]
        ok = ok and ids == sorted(ids, reverse=True)
    elif name.startswith('overzicht'):
        ok = d['oordeel'] in ('ok', 'aandacht', 'storing') and isinstance(d['red'], list) and isinstance(d['meld'], list) and len(d['meld']) <= 5
        ok = ok and all(r['e'] in (2, 3) for r in d['red']) and d['v'] == 1 and 'trunc' in d
        ok = ok and set(['name', 'ver', 'env', 'safe', 'up', 'heap', 'wifi', 'bat', 'pw', 'mode', 'na', 'ipm', 'nb', 'upd', 'klok']) <= set(d)
        sev = [r['e'] for r in d['red']]
        ok = ok and sev == sorted(sev, reverse=True)
    elif name.startswith('contacts'):
        ok = isinstance(d['c'], list) and all(set(['k', 'n', 't', 'min', 'live']) <= set(c) for c in d['c'])
    else:
        ok = True
    if not ok:
        print('VORM FOUT', p); bad += 1
print('%d JSON-bestanden gelezen, %d fout' % (n, bad))
sys.exit(1 if bad else 0)
