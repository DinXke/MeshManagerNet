#!/bin/bash
# Mutatietest van de CSRF-controle: breekt MeshManagerNet.cpp in een kopie op vier plekken; csrf_check.py moet elke keer FALEN.
D=$(cd "$(dirname "$0")" && pwd); S="$D/../../examples/simple_repeater/MeshManagerNet.cpp"; W=/tmp/wa_csrf; mkdir -p $W
m() { cp "$S" $W/m.cpp; python3 - "$2" "$3" $W/m.cpp <<'PY'
import sys
a,b,p=sys.argv[1],sys.argv[2],sys.argv[3]; s=open(p,encoding='utf-8').read()
assert s.count(a)>=1,("anker",a); open(p,'w',encoding='utf-8').write(s.replace(a,b,1))
PY
  if python3 "$D/csrf_check.py" $W/m.cpp >/dev/null; then echo "$1: NIET GEVANGEN (slecht)"; else echo "$1: gevangen"; fi; }
m "cfg-handler terug naar requireAuth" "static void handleCfgPost(AsyncWebServerRequest *req) {
  if (!requirePost(req)) return;" "static void handleCfgPost(AsyncWebServerRequest *req) {
  if (!requireAuth(req)) return;"
m "firmware-upload zonder controle" "if (!requirePost(req)) {
      _fw.answered = true;" "if (!requireAuth(req)) {
      _fw.answered = true;"
m "restore opent voor de controle" "restore_denied = !requirePost(req);
        up = File();" "up = File(); restore_denied = false; if (false) requirePost(req);"
m "nieuwe POST-route zonder controle" "_server.on(\"/api/pw\", HTTP_POST, handlePwPost);" "_server.on(\"/api/pw\", HTTP_POST, handlePwPost);
  _server.on(\"/api/nieuw\", HTTP_POST, handleNieuw);"
