# snapserver_rpc: JSON-RPC client tests

Tests for `components/snapserver_rpc` against a real snapserver (0.31 installed on the PC).
The same self test (`components/snapserver_rpc/srpc_selftest.c`) runs on the PC and on a board.

- `scan_test.c`: the scanner alone, on cases a snapserver doesn't produce (`\u` escapes and
  surrogate pairs, halves without partner, input split at every byte, a notification before the
  response, an error without an id, too deep nesting, cut values ending inside a UTF-8 sequence,
  70000 array elements, control characters and invalid UTF-8 (overlong, encoded surrogates,
  stray bytes) in values and literals, terminal escapes in an error message, garbage,
  `srpc_json_escape()`). No server needed.
- `fuzz_test.c`: random bytes, mutated real responses and generated hostile JSON (deep nesting,
  20 KB strings and keys, 30000 elements, long numbers), fed in random pieces; checks that every
  value stays within bounds, is clean and escapes correctly.
  Also builds as a libFuzzer target (coverage-guided).
- `hostile_test.c`: a fake server that never answers, drips one byte per 20 ms, floods
  notifications, answers another id, hangs up mid-response, sends random bytes, 100000 nested
  arrays, a 1 MB value or an error message with terminal escapes; plus refused and unreachable
  addresses, a listener whose server goes away, and no sockets left. Checks the return code and
  that no call takes longer than connect + response timeout.
- `load_test.c`: several threads calling at once against a server, checking that every result
  is complete.
- `host_test.c`: the self test on the PC: every call once, checked by reading the result back.
- `rpcserver.sh`: the netsim test server (`test/netsim/testserver.sh`) plus a stream `ctrl` that
  can be controlled. `ctrl_plugin.py` is its stream plugin: it answers every `Stream.Control`
  and `Stream.SetProperty` with "ok" and logs it to `$NETSIM_DIR/ctrl.log`.

The calls that change the server (volume, latency, names, mute, stream, group clients, adding and
removing a stream, stream control) undo their change, but only run them against the test server.

## On the PC

All commands from the repository root. Stop any other snapserver on this PC first (the test
server uses ports 1704, 1705 and 1780).

1. Tests without a server:
   ```sh
   F="-O1 -g -fsanitize=address,undefined -Icomponents/snapserver_rpc/include"
   gcc $F test/snapserver_rpc/scan_test.c -o /tmp/scan_test && /tmp/scan_test
   gcc $F -DCONFIG_SNAPSERVER_RPC_TIMEOUT_MS=500 components/snapserver_rpc/snapserver_rpc.c \
       test/snapserver_rpc/hostile_test.c -lpthread -o /tmp/hostile_test && /tmp/hostile_test
   gcc $F test/snapserver_rpc/fuzz_test.c -o /tmp/fuzz_test && /tmp/fuzz_test 1000000 seeds/*.json
   clang $F -fsanitize=fuzzer -DSRPC_LIBFUZZER test/snapserver_rpc/fuzz_test.c -o /tmp/srpc_fuzzer
   /tmp/srpc_fuzzer -max_total_time=600 corpus/   # corpus: a copy of the seeds
   ```
   Seeds for the fuzzer are responses captured from the test server (step 2), e.g.
   `printf '{"id":1,"jsonrpc":"2.0","method":"Server.GetStatus"}\n' | nc -q1 127.0.0.1 1705`.
2. Start the test server and a client to test as:
   ```sh
   NETSIM_DIR=/tmp/srpc-server test/snapserver_rpc/rpcserver.sh 750 &
   snapclient --host 127.0.0.1 --hostID srpc-test-self --player file:filename=null --logsink null &
   ```
3. Optional, to test `Server.DeleteClient` for real: a client that connects once and goes away
   (the test deletes disconnected clients whose id starts with `srpc-test`; without one it checks
   that an unknown id is refused):
   ```sh
   timeout 3 snapclient --host 127.0.0.1 --hostID srpc-test-del --player file:filename=null --logsink null
   ```
4. Build and run the self test (`write` for the calls that change the server):
   ```sh
   gcc -fsanitize=address,undefined -Icomponents/snapserver_rpc/include \
       components/snapserver_rpc/snapserver_rpc.c components/snapserver_rpc/srpc_selftest.c \
       test/snapserver_rpc/host_test.c -lpthread -o /tmp/host_test
   /tmp/host_test 127.0.0.1 1705 srpc-test-self write
   cat /tmp/srpc-server/ctrl.log
   ```
   Exit code = failed checks. `ctrl.log` lists each control command and property as it reached
   the plugin (`control {"command": "next"}`, `property {"volume": 55}`, ...).
5. Load: more clients on the server, then threads calling at once:
   ```sh
   for i in $(seq 1 30); do snapclient --host 127.0.0.1 --hostID srpc-load-$i \
       --player file:filename=null --logsink null & done
   gcc $F components/snapserver_rpc/snapserver_rpc.c test/snapserver_rpc/load_test.c \
       -lpthread -o /tmp/load_test && /tmp/load_test 127.0.0.1 1705 srpc-test-self 16 50
   ```

## On a board

1. Point the board at the test server **before** flashing a write test build, so the test can't
   run against your real server (it runs 5 s after the first connection):
   ```sh
   test/netsim/client.py point BOARD PC_IP 1704
   ```
2. Build with `CONFIG_SNAPSERVER_RPC_SELFTEST=y` (and `CONFIG_SNAPSERVER_RPC_SELFTEST_WRITE=y` for
   the calls that change the server), flash, and watch the log (tag `SRPC_TEST`). The last line
   says how much of the test task's 6 KB stack was never used.
3. Restore the board afterwards: `test/netsim/client.py restore BOARD`, and flash a build
   without the self test.

The read-only self test (`CONFIG_SNAPSERVER_RPC_SELFTEST_WRITE` off) is safe against any server.

## Hostile servers

The client only talks to the server it is connected to, but on an untrusted network that may be
anyone who answers the mDNS query. What a bad server can do:
- Memory: nothing is allocated; every buffer is fixed and bounded (values 63 bytes, numbers 23,
  method 31, error message 47, 10 nesting levels, array indices stop at 65535). Too deep nesting
  ends the call with `ESP_ERR_INVALID_SIZE`; longer values are cut at a UTF-8 boundary and flagged.
- Time: a call takes at most the timeout to connect plus the timeout for the response, however
  the server sends (or doesn't). A listener runs until its `keepGoing` says stop.
- Text: every value is cleaned: valid UTF-8, with control characters (C0, DEL, C1: terminal
  escapes, newlines) and invalid bytes replaced by `?`, so values are safe to log. They are not
  escaped: users that put them into HTML, JSON or a URL must escape them for that context
  (`srpc_json_escape()` for JSON; the stereo pair uses it).
- What it says is still believed: a fake server can report fake clients, groups and streams.

## Results (snapserver 0.31, 2026-12-16)

- PC: all 35 checks pass, also with the address and UB sanitizers; scanner test 52/52;
  hostile server 17/17 (every call within timeout + 5 ms); load: 16 threads x 50 rounds against
  32 clients, 1600 calls, 0.7 ms each, all complete. Fuzzing (ASan/UBSan): 2 million random
  and mutated inputs (1 billion values) and 12.7 million libFuzzer runs in 10 minutes, no
  finding.
- ADAU1961 board (Ethernet) against the test server: 35/35 in 0.7 s; the test task used 4.3 KB
  of its stack (the test's own data included). With 32 clients: 35/35, `Server.GetStatus`
  (875 values) took 240 ms on the board, ~7 ms per client, so the default 2 s timeout fits ~280
  clients. Against a real installation (9 clients, 1 stream), read-only: 8/8.
- Findings: snapserver 0.31 answers `Stream.AddStream` with `{"id": ...}`, not `stream_id` as
  documented (the client takes both); it trims trailing whitespace from names; it reports RPC
  version 23.0.0.
