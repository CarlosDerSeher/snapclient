# snapserver_rpc

JSON-RPC client for the snapserver control API (on the
server's TCP port, `CONFIG_SNAPSERVER_RPC_PORT`, default 1705). All 16 requests of snapserver
0.31 plus listening for the 11 notifications. Each call opens a short connection from the
calling task; responses are streamed through a scanner that reports values by path
(`server.groups.*.clients.*.host.ip`), so nothing is buffered and nothing is on the heap:
~0.8 KB of the caller's stack per call, no task, no socket while idle (the stereo pair task
still peaks at 2.4 KB of 3.25 KB; its MAC parsing no longer uses sscanf(), 1.1 KB of stack).
`srpc_self()` finds this client's group and stream, `srpc_self_stream_control()` sends
play/pause/next/previous to it (for the buttons of #267). The stereo pair uses it for its client list.
- Flash: ~9.8 KB with every call linked; a build only pays for the calls it uses
  (`--gc-sections`): +144 B in the default build, +2.7 KB net with the stereo pair (its own
  scanner, −1 KB, is gone). Per-call config switches would save ~80 B each, so there are none.
- Tested against snapserver 0.31 (`test/snapserver_rpc/`): every call on the PC and on the
  ADAU1961 board, including a controllable plugin stream, plus the read-only calls against a
  real installation (9 clients); 16 threads at once against 32 clients; a hostile fake server
  (never answers, drips, floods, hangs up, garbage, 1 MB values, 100000 nested arrays: every
  call ends within the timeout, nothing overflows); fuzzed under ASan/UBSan.
- A bad server (anyone answering the mDNS query on an untrusted network) can't overflow
  anything or block a call past its timeout, but what it reports is believed. Values are
  cleaned (valid UTF-8, no control characters, safe to log) but not escaped: users must
  escape them for HTML/JSON (`srpc_json_escape()`, used by the stereo pair).
- Large installations: `Server.GetStatus` costs the board ~7 ms per client, so the default 2 s
  timeout fits ~280 clients (`CONFIG_SNAPSERVER_RPC_TIMEOUT_MS`).
