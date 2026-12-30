# stereo_pair

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Two or more boards on the same Wi-Fi access point play in tighter sync than each on its own: a
follower plays by its leader's time to the server, mapped through the access point's TSF timer. How it
works and what it measured: [sync.md](../../doc/sync.md#stereo-pair-over-the-wi-fi-tsf). The protocol
and the rules are described at the top of `stereo_pair.c`.

- `stereo_pair_start()` starts the task. Without the option it does nothing.
- The web UI uses `stereo_pair_state_json()`, `stereo_pair_discover_json()`,
  `stereo_pair_add_follower()`, `stereo_pair_remove_follower()` and `stereo_pair_leave()`.
- The other boards are found in the snapserver's client list, through
  [`snapserver_rpc`](../snapserver_rpc/README.md).
- The follower stores its leader (`pair_leader` in [`settings_manager`](../settings_manager/README.md)).

Limits: all boards on the same access point, no Ethernet, no login between the boards, and both still
play both channels. While the leader is gone, a follower plays by its own time.

## Options (menuconfig → Stereo pair)

| Option | Default | |
|---|---|---|
| `CONFIG_SNAPCLIENT_STEREO_PAIR` | off | a task (3.25 KB stack) and 2 sockets plus one per link |
| `CONFIG_SNAPCLIENT_STEREO_PAIR_PORT` | 1790 | must be the same on all boards |
| `CONFIG_SNAPCLIENT_STEREO_PAIR_MAX_FOLLOWERS` | 1 | up to 4, limited by `CONFIG_LWIP_MAX_SOCKETS` |

The messages are a protocol between boards that can have different firmware versions: don't change
their layout without a new version.

## Test

[`test/sync`](../../test/sync/README.md) measures the offset between two boards with a sound card.
