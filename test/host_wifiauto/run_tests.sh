#!/bin/bash
# Draait alle host-tests van de nieuwe firmware-onderdelen. Vanuit WSL of Linux:  bash run_tests.sh
#   1. beslislogica netuitval          (wifiauto_test.cpp)
#   2. WifiAuto.cpp zelf met schimmen   (wifiauto_glue_test.cpp)
#   3. JSON-bouwers van de GUI-routes   (wifiauto_api_test.cpp + strikte JSON-controle in python)
#   4. IpMonitor-onderdelen             (wifiauto_ipm_test.cpp) als aanwezig
#   5. mutatietest
set -e
D=$(cd "$(dirname "$0")" && pwd)
S="$D/../../examples/simple_repeater"
cd "$D"
rm -rf /tmp/wa_json; mkdir -p /tmp/wa_json

# de ECHTE jsonEsc() uit de firmware, zodat het schermen getest wordt zoals het draait
awk '/^static void jsonEsc\(char \*dest/{f=1} f{print} f&&/^}/{exit}' "$S/MeshManagerNet.cpp" > jsonesc_real.inc
test -s jsonesc_real.inc || { echo "jsonEsc niet gevonden in MeshManagerNet.cpp"; exit 1; }

echo "== 1 logica"
g++ -std=c++11 -Wall -Wextra -O1 -I "$S" wifiauto_test.cpp -o /tmp/wa_logic_test
/tmp/wa_logic_test | tail -2

echo "== 2 WifiAuto.cpp"
g++ -std=c++11 -Wall -Wextra -I stubs -I "$S" wifiauto_glue_test.cpp "$S/AlertLog.cpp" -o /tmp/wa_glue_test
/tmp/wa_glue_test | tail -2

echo "== 3 GUI-JSON"
g++ -std=c++11 -Wall -Wextra -O1 -I "$S" wifiauto_api_test.cpp "$S/AlertLog.cpp" "$S/Overzicht.cpp" -o /tmp/wa_api_test
/tmp/wa_api_test | tail -3


echo "== AlertLog schrijft nooit naar flash (geen bestandssysteem in de bron)"
if grep -nE '#include *<(FS|SPIFFS|LittleFS|SD)\.h>|\bSPIFFS\b|->open\(|\bFile\b|fopen|fwrite' "$S/AlertLog.cpp" "$S/AlertLog.h" | grep -v '^\S*:[0-9]*: *[/*]' ; then
  echo "FOUT: AlertLog raakt een bestandssysteem aan"; exit 1
else echo "ok: geen bestandssysteem-aanroepen in AlertLog.*"; fi

if [ -f wifiauto_ipm_test.cpp ]; then
  echo "== 4 IpMonitor"
  g++ -std=c++11 -Wall -Wextra -I stubs -I "$S" wifiauto_ipm_test.cpp "$S/AlertLog.cpp" -o /tmp/wa_ipm_test
  /tmp/wa_ipm_test | tail -2
fi

if [ -f wifiauto_pw_test.cpp ]; then
  echo "== 4b PowerWatch"
  # PowerWatch.cpp haalt "MyMesh.h" uit zijn EIGEN map; in een tijdelijke map vindt hij de schim in stubs/
  rm -rf /tmp/wa_pw; mkdir -p /tmp/wa_pw
  cp "$S/PowerWatch.cpp" "$S/PowerWatch.h" "$S/BrownOut.h" "$S/AlertLog.h" wifiauto_pw_test.cpp jsonesc_real.inc /tmp/wa_pw/
  g++ -std=c++11 -Wall -Wextra -DRTC_DATA_ATTR= -I stubs -I /tmp/wa_pw /tmp/wa_pw/wifiauto_pw_test.cpp "$S/AlertLog.cpp" -o /tmp/wa_pw_test
  /tmp/wa_pw_test | tail -2
fi

echo "== CSRF: elke POST-route gaat via requirePost() (statische controle)"
python3 csrf_check.py "$S/MeshManagerNet.cpp"

echo "== strikte JSON-controle van alle uitvoer (python3)"
python3 json_check.py

echo "== CSRF-controle zelf: gebroken varianten moeten gevangen worden"
bash csrf_mut.sh

echo "== 4c NtpClient + klokregel + SNTP"
g++ -std=c++11 -Wall -Wextra -O1 -I "$S" wifiauto_ntp_test.cpp -o /tmp/wa_ntp_test
/tmp/wa_ntp_test | tail -2
g++ -std=c++11 -Wall -Wextra -I stubs -I "$S" -I . wifiauto_ntpclient_test.cpp -o /tmp/wa_ntpclient_test
/tmp/wa_ntpclient_test | tail -2

echo "== klokregel/SNTP: gebroken varianten moeten gevangen worden"
bash mutate_ntp.sh

echo "== 5 mutatietest"
bash mutate.sh
