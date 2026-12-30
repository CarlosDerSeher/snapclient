# timefilter

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Kalman filter for the time difference to the snapserver and its drift, a C port of
[Resonate-Protocol/time-filter](https://github.com/Resonate-Protocol/time-filter) (Apache 2.0, see
`LICENSE`).

- `TIMEFILTER_Insert()` adds a measurement with its largest possible error (half the round trip), so
  slow answers count less.
- `TIMEFILTER_get_offset()` returns the difference for a given local time. The drift is included once
  it is statistically significant.
- `TIMEFILTER_isFull()` tells whether at least n measurements are in. The player starts at 29
  (`LATENCY_TIME_FILTER_FULL` in `lightsnapcast/include/player.h`).

The filter has no lock; the player protects it. Its parameters are set where `player.c` calls
`TIMEFILTER_Init()`. No heap allocation.

It is on by default (`CONFIG_SNAPCLIENT_USE_TIMEFILTER`, Snapclient Configuration); without it the
player uses a median ([`libmedian`](../libmedian/README.md)).

[`test/sync`](../../test/sync/README.md) measures its effect between two boards; `CONFIG_SNAPCLIENT_SYNC_DIAG`
logs the sync of one board.
