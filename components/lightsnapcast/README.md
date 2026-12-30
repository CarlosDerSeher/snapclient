# lightsnapcast

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

The snapcast protocol and the synchronized player. How a stream is played as a whole is in
[codebase.md](../../doc/codebase.md#how-a-stream-is-played), the sync and its measurements in
[sync.md](../../doc/sync.md).

| File | |
|---|---|
| `snapcast.c` | (de)serializes the snapcast messages; a port of bridadan's libsnapcast |
| `snapcast_protocol_parser.c` | reads the messages from the connection, byte by byte |
| `pcm_pool.c` | fixed pool of PCM chunks between decoder and player |
| `pcm_rechunk.c` | splits and joins Opus packets into chunks of the pool's size |
| `player.c` | the player task: start, sync corrections, I2S |
| `frame_shift.c` | drops or adds one frame without a click |

## Path of a chunk

The http task (`main/main.c`) gets a free chunk with `player_chunk_get()`, decodes into it and hands
it over with `player_chunk_submit()`. The player task plays it at its server time and returns it to
the pool. Volume and filters are applied in the player task, through the callback set with
`player_set_chunk_dsp_cb()`.

## Rules

- No heap allocation while playing. The pool is built when the stream starts and rebuilt only if the
  format or the server buffer changes.
- A chunk is one contiguous block. It may be in IRAM: read and write aligned 32-bit words only.
- Without PSRAM the pool leaves 32 KB of DRAM free (`PCM_POOL_DRAM_RESERVE`). If the server buffer
  doesn't fit, the client stays silent and logs it.
- 16-bit stereo only.
- `player_set_event_cb()` callbacks run in the player or decoder task: short, no blocking.

## Options

The component has no Kconfig file. These options change it: `CONFIG_SNAPCLIENT_USE_TIMEFILTER`
(Snapclient Configuration), `CONFIG_SNAPCLIENT_I2S_CLK_APLL` and `CONFIG_OUTPUT_DELAY_ADJUST_US`
(Audio Board). The tuning values of the sync are defines at the top of `player.c`, each with its reason.

## Test

On a PC: [`test/softsync`](../../test/softsync/README.md) (`frame_shift.c`) and
[`test/rechunk`](../../test/rechunk/README.md) (`pcm_rechunk.c`). On a board:

- [`test/sync`](../../test/sync/README.md): offset between two boards;
- [`test/maxbuf`](../../test/maxbuf/README.md): largest server buffer;
- [`test/netsim`](../../test/netsim/README.md): bad Wi-Fi;
- [`test/i2sfault`](../../test/i2sfault/README.md): start without I2S callbacks.

`CONFIG_SNAPCLIENT_SYNC_DIAG` and `CONFIG_SNAPCLIENT_HEAP_DIAG`
([`diagnostics`](../diagnostics/README.md)) log resyncs, the queue and the RAM.
