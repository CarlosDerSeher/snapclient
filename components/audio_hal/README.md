# audio_hal

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Common interface to the audio codecs, and the drivers of the codecs on the ready-made boards. Taken
from ESP-ADF v2.6. The drivers for DACs on your own board are in
[`custom_board`](../custom_board/README.md) and use the same interface.

A driver is a table of functions (`audio_hal_func_t`: init, start/stop, I2S format, mute, volume,
power amplifier, delay). `audio_hal_init()` takes the table; the rest of the firmware only calls
`audio_hal_*()` and doesn't know the codec.

`driver/tas5805m` belongs to the Korvo DU1906 board. The TAS5805M driver with EQ and web UI
settings is `custom_board/tas5805m`.

## Changed from ADF

- `audio_codec_get_delay` / `audio_hal_get_delay()`: the time from the I2S input to the analog
  output, so boards with different codecs play in sync. Optional: a driver that doesn't know it
  leaves it out. `audio_hal_frames_to_ns()` converts a value given in frames.
- `audio_hal_init()` calls the codec's init again, 100 ms apart and up to 5 times in all, if it
  returns `ESP_FAIL`. A driver must report the failure and stand a second call.
- es8388: three writes to undocumented registers are commented out, they caused loud noise between
  I2S init and I2S enable. The power amplifier is off while idle.

## Test

- Delay of a codec: [`test/dacdelay`](../../test/dacdelay/README.md), or
  [`test/sync`](../../test/sync/README.md) against a board whose delay is known.
- `test/` in this folder is ADF's own unit test and isn't used here.

It has no menuconfig options; the codec follows from the board.
