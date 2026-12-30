# buttons

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Reads the board's keys and reports volume up/down, play/pause, next and previous. What the keys do
for the user is in [hardware.md](../../doc/hardware.md#buttons).

- `buttons_init(cb)` sets up the keys; `cb` runs in the esp_timer task, so it must be short and
  must not block. `main.c` only notes the action there, and the http task applies it.
- The keys come from the board's `INPUT_KEY_DEFAULT_INFO()` in `board_def.h`, for the custom board
  from its menuconfig GPIOs. GPIO keys and the touch pads of the ESP32 work, ADC keys are skipped.
- `key_map[]` in `buttons.c` says which click or hold triggers which action.
- Clicks and holds are detected by `espressif/button` from the component registry
  (`idf_component.yml`).
- Nothing may call `esp_sleep_enable_gpio_wakeup()` after `buttons_init()`: IDF refuses it once the
  touch keys can wake the chip.

Next and previous are reported, but `main.c` doesn't act on them yet (see
[TODO.md](../../TODO.md)).

## Options

| Option | Default | |
|---|---|---|
| `CONFIG_SNAPCLIENT_BUTTONS` | off | on in the defaults of boards with usable keys |
| `CONFIG_SNAPCLIENT_BUTTONS_VOLUME_STEP` | 5 | percent per press |
| `CONFIG_SNAPCLIENT_BUTTON_VOLUP_GPIO`, `..._VOLDOWN_GPIO`, `..._PLAY_GPIO` | -1 | custom board only |
| `CONFIG_SNAPCLIENT_BUTTONS_ACTIVE_HIGH` | off | custom board only |

## Test

On a board: press each key while playing and while idle, and check the volume and mute shown in a
snapcast app. While idle a press can take a little more than 1 s.
