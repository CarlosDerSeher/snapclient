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
- `esp32_s3_korvo2_v3`, `esp32_s3_korvo2l_v1`, `esp32_s3_box`, `esp32_s3_box_lite` and
  `esp32_c6_devkit` build, but nobody has tried them on a board yet. Only the speaker output is set
  up: microphone, display, LEDs, SD card and keys are not used. The menu shows them only for their
  chip.
  - The Korvo-2L has no MCLK; its ES8311 makes its clock from BCLK, for 16 bit only.
  - The C6-DevKit has no codec itself: it needs an ES8311 on the pins in `board_pins_config.c`.
- `esp32_c3_lyra` isn't supported: it is commented out in `Kconfig.projbuild` and `CMakeLists.txt`.
  Its speaker output is PDM, which the player can't do, and its `board.c` still uses ADF's display
  and LED service, which isn't in this project.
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
