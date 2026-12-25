# snmp: SNMP agent against the net-snmp tools

Compiles the protocol code of `components/ui_http_server/ui_snmp.c` for the PC with stubs for ESP-IDF
(address and undefined behavior sanitizer on), then queries it with snmpget, snmpwalk, snmpbulkwalk
and snmpbulkget, and sends it 50000 damaged requests.

```
sudo apt install snmp     # Linux, glibc 2.38 or newer, gcc, python3
test/snmp/run.sh
```

It ends with `SNMP test passed`. The part that talks to lwIP and NVS is not covered.
