# softsync: one frame more or less without a click

To stay in sync, the player drops or adds one frame every few seconds. `frame_shift()`
(`components/lightsnapcast/frame_shift.c`) spreads that over a whole chunk, so that the waveform
has no step. `host_test.c` checks it on a PC, without a board:

- the error against a sine at the exact position, for all chunk lengths from 64 to 399 frames and
  the usual ones (PCM, Opus, FLAC), dropping and adding
- the first and last frames and the extra frame, so that nothing is lost between two chunks
- chunks that are too short stay unchanged; silence, DC and full scale
- no access outside the chunk

```sh
gcc -Wall -Wextra -g -fsanitize=address,undefined -Icomponents/lightsnapcast/include \
    test/softsync/host_test.c components/lightsnapcast/frame_shift.c -lm -o /tmp/softsync
/tmp/softsync
```

It ends with `all checks passed`.

Measured on boards: [doc/sync.md](../../doc/sync.md#sync-corrections-without-a-click).
