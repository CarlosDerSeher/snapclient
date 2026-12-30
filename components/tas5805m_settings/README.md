# tas5805m_settings

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Settings of the TAS5805M amplifier: stored in NVS (namespace `tas5805m_cfg`), applied to the chip and
served as JSON to the web UI's DAC and EQ pages. Empty unless `CONFIG_DAC_TAS5805M` is chosen. The
driver is `custom_board/tas5805m`.

- Settings: analog gain, DAC mode, modulation and switching frequency, mixer, EQ (15 bands or
  presets), gain per channel. The volume and the state of the chip aren't stored.
- They are applied in two steps, because the chip takes some of them only while the I2S clock runs:
  `tas5805m_settings_apply_early()` at init, `tas5805m_settings_apply_delayed()` at the first
  playback (through `tas5805m_settings_codec_started()`).
- The web UI gets the schema (names, limits) and the values separately: `/api/dac/schema`,
  `/api/dac/settings`, `/api/eq/schema`, `/api/eq/settings`.

The JSON is built with cJSON on the heap and is large, so this needs a board with PSRAM (see
[TODO.md](../../TODO.md)).

## Options

None of its own. `CONFIG_DAC_TAS5805M_EQ_SUPPORT` (Custom Audio Board, off by default) adds the EQ.

## Test

Needs the hardware: change each setting while playing and while idle, restart, and check that the page
shows it and that it is audible.
