# audio_board

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Pins, codec and keys of the ready-made boards, plus the *Audio Board* menu of menuconfig. Taken
from ESP-ADF v2.6. For your own board use [`custom_board`](../custom_board/README.md); its options
are in this component's `Kconfig.projbuild` too.

- One folder per board: `board_def.h` (pins, keys, codec), `board.c` (`audio_board_init()`,
  starts the codec through [`audio_hal`](../audio_hal/README.md)) and `board_pins_config.c`
  (`get_i2s_pins()`, `get_i2c_pins()` and the like). `CMakeLists.txt` compiles only the folder of
  the board chosen in menuconfig.
- `esp32_c3_lyra`, `esp32_c6_devkit` and the `esp32_s3_*` folders aren't supported yet: they are
  commented out in `Kconfig.projbuild` and `CMakeLists.txt`. Their `board.c` and `board.h` still use
  ADF's display and LED service, which isn't in this project. With that code removed, as for the
  LyraT boards, all but the C3 compile (BOX-Lite also needs `board_i2s_pin_t` instead of
  `i2s_pin_config_t` in `board_pins_config.c`); none was tried on a board. The C3-Lyra's speaker
  output is PDM, which the player doesn't support.
- `stateleds/`: the status LEDs, see [hardware.md](../../doc/hardware.md#status-leds). `main.c`
  sets them.

## Changed from ADF

- Added: AI-Thinker ES8388, Muse Luxe, the status LEDs and all options below the board choice.
- ADF's SD card and ADC key setup isn't used. The key tables in `board_def.h` are read by
  [`buttons`](../buttons/README.md).

## Options

| Option | |
|---|---|
| *Audio board* | the board, or `CONFIG_AUDIO_BOARD_CUSTOM` |
| `CONFIG_SNAPCLIENT_STATELEDS` | status LEDs, one GPIO each for play, idle and mute |
| `CONFIG_OUTPUT_DELAY_ADJUST_US` | added to the output delay the codec driver reports |
| `CONFIG_SNAPCLIENT_I2S_CLK_APLL` | I2S clock from the APLL; on for the LyraT 4.3 |

## Test

Build the PlatformIO envs of the ready-made boards with [`test/buildall`](../../test/buildall).
The sound itself needs the board.
