# custom_board

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Board support for your own hardware: an ESP32 with one of the DACs below, all pins set in
menuconfig. Used when *Audio Board* → *Custom audio board* (`CONFIG_AUDIO_BOARD_CUSTOM`) is chosen.
It takes the place of a board folder in [`audio_board`](../audio_board/README.md).

- `generic_board/`: the board itself, pins from menuconfig.
- One folder per DAC with its driver, an `audio_hal_func_t` table for
  [`audio_hal`](../audio_hal/README.md). Only the chosen one is compiled.

| DAC | Option | Reports its delay |
|---|---|---|
| ADAU1961 | `CONFIG_DAC_ADAU1961` | 25 frames |
| PCM51xx, TAS57xx | `CONFIG_DAC_PCM51XX` | 20 frames |
| PCM5102A | `CONFIG_DAC_PCM5102A` | 23 frames |
| MA120 | `CONFIG_DAC_MA120` | no |
| MA120x0 | `CONFIG_DAC_MA120X0` | no |
| MAX98357 | `CONFIG_DAC_MAX98357` | no |
| TAS5805M | `CONFIG_DAC_TAS5805M` | no |
| PT8211 | `CONFIG_DAC_PT8211` | no |

DACs without a volume control (e.g. PCM5102A, MAX98357) need the software volume of
[`dsp_processor`](../dsp_processor/README.md). The pins and the other options are described in
[configuration.md](../../doc/configuration.md); they are defined in
`components/audio_board/Kconfig.projbuild`. The EQ of the TAS5805M needs
`CONFIG_DAC_TAS5805M_EQ_SUPPORT`, its settings are in
[`tas5805m_settings`](../tas5805m_settings/README.md).

## Adding a DAC

1. Driver in its own folder with an `audio_hal_func_t` table. Return `ESP_FAIL` from init if the
   chip doesn't answer: init is tried again, and a new OTA image is only confirmed when the DAC
   works.
2. An option in the DAC choice of `components/audio_board/Kconfig.projbuild`, the sources in
   `CMakeLists.txt` and the table in `generic_board/board.c`.
3. Its name in `components/ui_http_server/device_info.c`.
4. If you know it, the output delay (`audio_codec_get_delay`).

## Test

[`test/buildall`](../../test/buildall) builds the boards in `platformio.ini`;
[`test/dacdelay`](../../test/dacdelay/README.md) measures the output delay.
