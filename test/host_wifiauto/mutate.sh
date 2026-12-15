#!/bin/bash
# Mutatietest: breekt de logica expres op zes plekken en eist dat de test dan FAALT.
# Zo is te zien dat de test iets bewaakt en niet altijd groen is.
D=$(cd "$(dirname "$0")" && pwd)
S=$D/../../examples/simple_repeater/WifiAutoLogic.h
W=/tmp/wa_mut
rm -rf $W; mkdir -p $W
cp "$D/wifiauto_test.cpp" $W/
m() {
  cp "$S" $W/WifiAutoLogic.h
  python3 - "$2" "$3" "$W/WifiAutoLogic.h" <<'EOF'
import sys
a, b, p = sys.argv[1], sys.argv[2], sys.argv[3]
s = open(p).read()
assert s.count(a) == 1, ("anker niet precies 1x", a, s.count(a))
open(p, "w").write(s.replace(a, b))
EOF
  g++ -std=c++11 -O1 -I$W $W/wifiauto_test.cpp -o $W/t 2>&1 | head -3
  echo "$1: $($W/t | tail -1)"
}
m "M1 onbekend telt als waar" "if (r != WA_T) { s.rts_valid" "if (r == WA_F) { s.rts_valid"
m "M2 geen startvenster" "if (o.uptime_ms < (uint32_t)c.grace_min * 60000UL) {" "if (false) {"
m "M3 netwerkingangen niet gemaskeerd" "&& !waMeasurableOff(i)) in[i] = WA_U;" "&& false) in[i] = WA_U;"
m "M4 blokkade genegeerd" "if (o.blocked) {" "if (false) {"
m "M5 venster-timeout zet uit" "s.phase = WA_PH_WATCH; s.phase_since = o.now; s.why = WA_WHY_TIMEOUT;" "s.phase = WA_PH_SLEEP; s.next_window=o.now+every_ms; return WA_ACT_SLEEP;"
m "M6 geen lading-terug-venster" "if (edge) s.edge_pend = true;" ""
m "M7 lege regel is waar" "if (n == 0) return WA_U;" "if (n == 0) return WA_T;"
m "M8 EN gedraagt zich als OF" "if (nf) return WA_F;" "if (nt) return WA_T; if (nf) return WA_F;"
