#!/bin/bash
# Mutatietest van de klokregel en de SNTP-controle: breekt ClockRule.h en SntpLogic.h opzettelijk en
# eist dat de test dan FAALT. Vooral: een verboden 'achteruit zetten' moet gevangen worden.
D=$(cd "$(dirname "$0")" && pwd); S=$D/../../examples/simple_repeater; W=/tmp/wa_mut2
rm -rf $W; mkdir -p $W; cp "$D/wifiauto_ntp_test.cpp" $W/
m() {  # naam bestand oud nieuw
  cp "$S/ClockRule.h" "$S/SntpLogic.h" $W/
  python3 - "$3" "$4" "$W/$2" <<'PY'
import sys
a, b, p = sys.argv[1], sys.argv[2], sys.argv[3]
s = open(p).read()
assert s.count(a) == 1, ("anker niet precies 1x", a, s.count(a))
open(p, "w").write(s.replace(a, b))
PY
  g++ -std=c++11 -O1 -I$W $W/wifiauto_ntp_test.cpp -o $W/t 2>&1 | head -3
  echo "$1: $($W/t | tail -1)"
}
m "N1 achteruit zetten toegestaan (strict)" ClockRule.h "if (strict && delta < 0) return CLK_VOOR;" ""
m "N2 achteruit zetten toegestaan (site)" ClockRule.h "  if (delta < 0) return CLK_VOOR;" ""
m "N3b achteruit zetten toegestaan: beide terug-controles weg" ClockRule.h "if (strict && delta < 0) return CLK_VOOR;" "if (false) return CLK_VOOR;"
m "N4 32-bit verschil (omklappen)" ClockRule.h "int64_t delta = (int64_t)epoch - (int64_t)now;" "int32_t delta = (int32_t)(epoch - now);"
m "N5 venster niet bewaakt" ClockRule.h "if (!clkPlausible(epoch)) return CLK_BUITEN;" ""
m "N6 kleine stap toch zetten" ClockRule.h "if (delta < CLOCK_OWN_MIN_STEP_S) return CLK_GELIJK;" ""
m "N7 oude ondergrens 2025" ClockRule.h "1780272000UL" "1735689600UL"
m "N8 SNTP: afzender niet gecontroleerd" SntpLogic.h "if (src_ip != want_ip) return SNTP_BRON;" ""
m "N9 SNTP: kiss-of-death geaccepteerd" SntpLogic.h "if (p[1] == 0) return SNTP_KOD;" ""
m "N10 SNTP: originate niet gecontroleerd" SntpLogic.h "if (sntpBE(p + 24) != orig_hi || sntpBE(p + 28) != orig_lo) return SNTP_ORIGIN;" ""
m "N11 SNTP: onsynchroon geaccepteerd" SntpLogic.h "if (li == 3) return SNTP_LI;" ""
m "N12 SNTP: geen era-overloop (era 1 verkeerd)" SntpLogic.h "return ntp_sec + (uint32_t)NTP_ERA1_ADD;" "return ntp_sec;"
m "N13 schema: geen wachttijd" SntpLogic.h "bool backoff = s.has_retry && !ntpPassed(now, s.retry_at);" "bool backoff = false;"
m "N14 schema: poging zonder wifi" SntpLogic.h "  if (!wifi_up) {
    bool was = s.busy;" "  if (false) {
    bool was = s.busy;"
