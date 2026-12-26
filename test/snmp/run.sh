#!/bin/bash
# Query the SNMP agent's protocol code with the net-snmp tools (package snmp), needs glibc 2.38.
#   test/snmp/run.sh
set -eu
cd "$(dirname "$0")"
PID=; T=$(mktemp -d); trap 'kill $PID 2>/dev/null || true; rm -rf "$T"' EXIT
# every header the agent includes is replaced by stubs.h
cp stubs/stubs.h "$T/"; mkdir -p "$T/lwip/priv"
for h in ui_live player board_name settings_manager wifi_interface network_interface http_auth \
         esp_app_desc esp_heap_caps esp_log esp_system esp_timer esp_http_server nvs sdkconfig \
         lwip/priv/tcpip_priv lwip/udp; do echo '#include "stubs.h"' > "$T/$h.h"; done
mkdir "$T/a" "$T/a/b" "$T/a/b/c" "$T/a/components" "$T/a/components/ui_http_server"
cp ../../components/ui_http_server/ui_snmp.[ch] "$T/a/components/ui_http_server/"
cp test_snmp.c "$T/a/b/c/"
gcc -g -Wall -Wno-unused \
  -Wl,--unresolved-symbols=ignore-all -I "$T" "$T/a/b/c/test_snmp.c" -o "$T/agent"
"$T/agent" & PID=$!
sleep 1
O="-v2c -On -t 1 -r 1"; H=127.0.0.1:1161; P=.1.3.6.1.4.1.8072.9999.9999
snmpwalk $O -c test $H .1 | grep -v "No more" | tee "$T/walk"
[ "$(wc -l < "$T/walk")" = 19 ]
snmpbulkwalk $O -c test $H .1 | grep -v "No more" > "$T/bulk"; cmp "$T/walk" "$T/bulk"
snmpget $O -c test $H $P.8.0 | grep -q -- 'INTEGER: -61'
snmpget $O -c test $H $P.6.0 | grep -q -- 'INTEGER: -1'
snmpget $O -c test $H $P.4.0 | grep -q 'Gauge32: 870'
snmpget $O -c test $H $P.5.0 | grep -q 'Counter32: 4000000000'
snmpget $O -c test $H $P.10.0 | grep -q 'Gauge32: 128'
snmpget $O -c test $H $P.8 | grep -q 'No Such Object'
snmpbulkget $O -c test -Cn1 -Cr50 $H .1.3.6.1.2.1.1.1 .1 $P.11 | tail -1 | grep -q 'No more variables'
if snmpget $O -c wrong $H $P.8.0 2>/dev/null; then echo "unexpected answer"; exit 1; fi
if snmpget -v1 -t 1 -r 0 -c test $H $P.8.0 2>/dev/null; then echo "unexpected answer"; exit 1; fi
if snmpset $O -c test $H $P.8.0 i 1 2>/dev/null; then echo "unexpected answer"; exit 1; fi
# damaged and random requests must not crash it (address sanitizer)
python3 - <<'PY'
import random, socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
ok = bytes.fromhex("302902010104047465 7374a51e020101020100020114301330110 60d2b06010401bf08ce0fce0f01000500".replace(" ", ""))
random.seed(1)
for _ in range(50000):
    b = bytearray(ok)
    for _ in range(random.randint(1, 4)):
        b[random.randrange(len(b))] = random.randrange(256)
    s.sendto(bytes(b[:random.randint(0, len(b))] if random.random() < .3 else b), ("127.0.0.1", 1161))
PY
snmpget $O -c test $H $P.1.0 | grep -q v1
kill -0 $PID
echo "SNMP test passed"
