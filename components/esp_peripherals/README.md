# esp_peripherals

> **Note:** This README was written by an AI from the source code and hasn't been checked by a human
> yet. Don't rely on it completely; if in doubt, the code is right.

Peripheral drivers from ESP-ADF v2.6. **Only `driver/i2c_bus` is compiled**: the I2C access of the
codec drivers in [`audio_hal`](../audio_hal/README.md) and
[`custom_board`](../custom_board/README.md). The other files (keys, LEDs, SD card, Wi-Fi, ...) are
kept from ADF but not built; the keys are in [`buttons`](../buttons/README.md) and the Wi-Fi in
[`network_interface`](../network_interface/README.md).

## Changed from ADF

- `CMakeLists.txt` builds only `i2c_bus.c`.
- `i2c_bus` cleans up properly after a failed setup, so a codec's init can be tried again.
- Adapted to newer ESP-IDF versions.

It has no menuconfig options. `test/` is ADF's own unit test and isn't used here.
