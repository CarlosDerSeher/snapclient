#!/usr/bin/env python3
"""Stream plugin for the JSON-RPC test: a player that can do everything.

snapserver starts it for the stream "ctrl" (rpcserver.sh) and talks
JSON-RPC over stdin/stdout. Every Control and SetProperty request is
answered with "ok" and appended to the log file (--log=PATH), so the test
can check what reached the plugin. The metadata has a title longer than the
client's value buffer and non-ASCII text.
"""
import json
import sys

log_path = None
for a in sys.argv[1:]:
    if a.startswith("--log="):
        log_path = a[len("--log="):]

props = {
    "playbackStatus": "playing",
    "loopStatus": "none",
    "shuffle": False,
    "volume": 50,
    "mute": False,
    "rate": 1.0,
    "position": 12.5,
    "canGoNext": True,
    "canGoPrevious": True,
    "canPlay": True,
    "canPause": True,
    "canSeek": True,
    "canControl": True,
    "metadata": {
        "title": "A title that is much longer than the sixty-three bytes a value may have",
        "artist": ["Ärtist \"quoted\"", "Second"],
        "album": "Ünïcode ☃",
        "duration": 180.0,
    },
}


def send(msg):
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()


def log(line):
    if log_path:
        with open(log_path, "a") as f:
            f.write(line + "\n")


send({"jsonrpc": "2.0", "method": "Plugin.Stream.Ready"})
for line in sys.stdin:
    try:
        req = json.loads(line)
    except ValueError:
        continue
    method = req.get("method", "")
    params = req.get("params", {})
    rid = req.get("id")
    if method == "Plugin.Stream.Player.GetProperties":
        send({"jsonrpc": "2.0", "id": rid, "result": props})
    elif method == "Plugin.Stream.Player.Control":
        log("control " + json.dumps(params, sort_keys=True))
        send({"jsonrpc": "2.0", "id": rid, "result": "ok"})
    elif method == "Plugin.Stream.Player.SetProperty":
        log("property " + json.dumps(params, sort_keys=True))
        props.update({k: v for k, v in params.items() if k in props})
        send({"jsonrpc": "2.0", "id": rid, "result": "ok"})
        send({"jsonrpc": "2.0", "method": "Plugin.Stream.Player.Properties",
              "params": props})
    elif rid is not None:
        send({"jsonrpc": "2.0", "id": rid,
              "error": {"code": -32601, "message": "Method not found"}})
