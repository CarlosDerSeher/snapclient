# Hardware notes

Details behind the short [Hardware](../README.md#hardware) section of the README.

## GPIO12 and the flash voltage (ESP32)
At reset the ESP32 reads **GPIO12 (MTDI)** to choose the supply of its SPI flash: low → 3.3 V,
high → **1.8 V**. Almost all ESP32-WROOM modules (and most WROVER modules) have a 3.3 V flash. If
anything pulls GPIO12 high at reset, e.g. I2C SDA with a pull-up, as on the **ADAU1961 board**
(SDA on GPIO12), that flash runs out of spec:

- It may not boot at all (flash ID `ff`/`ffff`, as seen with a WROVER module).
- Or it boots and **crashes at random**, every few minutes to hours, also when idle and more
  often with light sleep on: `IllegalInstruction` at a valid instruction, `LoadProhibited` /
  `StoreProhibited` with addresses whose top bits are wrong (`0x80…` instead of `0x40…`), in
  tasks that have nothing to do with each other.

How to tell: the ROM boot line on the serial port shows `boot:0x33` instead of `boot:0x13` (bit 5
is GPIO12), and the firmware logs the flash chip and the voltage it runs at once per boot, tag
`FLASHVDD`, with `MISMATCH` if they don't fit:

```
FLASHVDD: flash 204016 (XMC XM25QH, 3.3 V part), VDD_SDIO 1.9 V (1.8 V boosted) via RTC register (bootloader); GPIO12 high at reset (strap 0x33), eFuse force 0 reg 0 tieh 0
FLASHVDD: MISMATCH: 3.3 V flash on 1.9 V VDD_SDIO (GPIO12 high at reset, eFuse not set: burn set_flash_voltage 3.3V)
```

Fixes:

- **New boards: keep GPIO12 free of pull-ups**, or use it only for something that is low or
  floating at reset (move I2C SDA to another pin).
- **Existing boards: burn the flash voltage eFuse.** It makes the ESP32 ignore GPIO12 and always
  use 3.3 V. This is **permanent**; do it only if the flash is a 3.3 V part (check the
  `FLASHVDD` line, or the flash ID from `esptool.py flash_id`):
  ```bash
  espefuse.py --port PORT set_flash_voltage 3.3V
  ```
  Then reset the board with the EN button or a power cycle; a software restart keeps the old
  1.8 V setting.
  Without a serial port, build with **Burn the 3.3 V flash voltage eFuse if needed**
  (`CONFIG_SNAPCLIENT_FLASH_VDD_FUSE`, menuconfig → Snapclient Diagnostics) and install it over
  OTA. At boot it burns the eFuse only for a known 3.3 V flash with GPIO12 high at reset, then
  resets itself so the eFuse takes effect. Once the eFuse is burned the option does nothing, so you
  can leave it on. It is off by default, because the eFuse can't be undone.

Three ADAU1961 boards that crashed every 5 to 50 minutes this way ran without a crash for hours,
idle and playing, once the eFuse was burned.

## LED VU meter

`CONFIG_SNAPCLIENT_LED_VU_METER` (menu "LED VU meter", off by default) shows the level of the
music being played on a WS2812 strip: a bar on a dBFS scale (RMS per chunk, default -30 to
0 dB, all LEDs off to all on), the topmost lit LED dimmed in proportion, instant attack and a
24 dB/s release. While the client is muted only the first LED is lit, in red. GPIO, number of
LEDs, colors (default green, mute red), brightness (default 10 %) and range are set in
menuconfig. `sdkconfig.defaults.amped-esparagus` turns it on for the board's 8 LEDs on GPIO12.

- The level doesn't depend on the volume: the decoder measures each chunk before the DSP and
  the software volume (`pcm_chunk_measure_level()`, estimated ~20 us per 20 ms chunk, not measured). The player hands
  the chunk to the meter right before playing it (`player_set_chunk_tap()`), so the bar is in
  step with what you hear; a priority 2 task draws it ~33 times a second.
- The mute LED needs no RMT channel: WS2812 LEDs keep their color until new data comes, so
  the meter draws it and deletes the strip right away.
- Without audio the LEDs are off and the strip's RMT channel is deleted (an enabled channel
  holds a power management lock and would keep the chip out of light sleep). The data pin is
  then driven low, never high: GPIO12 is a strapping pin, see above.
- Brightness: the Amped-Esparagus feeds all 8 LEDs through one 100 ohm resistor, so keep it low.
- `espressif/led_strip` is only fetched when the option is on.

## Boards without PSRAM
On modules without PSRAM (e.g. ESP32-WROOM) internal RAM is the limit, and most of it holds the
decoded audio buffer. Its length is the server buffer (`buffer` in `/etc/snapserver.conf`), so the
largest buffer the client can hold depends on the codec, the sample rate and whether Opus support is
built in:

| Stream (16 bit, stereo) | Opus enabled (default) | Opus disabled | Minimum RAM |
|---|---|---|---|
| FLAC 44.1 kHz | **950** / 1000 ms | **1000** / 1050 ms | **1000** / 1050 ms |
| FLAC 48 kHz | **875** / 925 ms | **925** / 975 ms | **925** / 975 ms |
| PCM 44.1 kHz | **1200** / 1250 ms | **1250** / 1300 ms | **1250** / 1300 ms |
| Opus 48 kHz | **925** / 975 ms | – | – |

The first (bold) value is **safe**: it played 8 out of 8 times right after a reset, with 2 chunks
(about 50 ms) to spare. The second is the **maximum** that played 3 out of 3 times, and it **does
not always fit**: what Wi-Fi holds when the stream starts varies by a chunk or two. Both were
measured with Improv provisioning on, which holds about 7 KB until it ends, about 17 s after boot
(10 s after Wi-Fi has an IP). Near these values the buffer may not fit before that: the client then
stays silent and starts playback once Improv has ended. With Improv turned off it starts right away.

Measured with `test/maxbuf` on an ESP32-WROOM (ADAU1961 board, Wi-Fi, no Ethernet support built in,
no DSP, no UDP logger, web UI on, IDF 5.5.5) in 25 ms steps. **Minimum RAM** is `sdkconfig.defaults.minram`
(PlatformIO env `adau1961-esp32-minram`): Opus, Ethernet, DSP, IPv6 and SNTP off. Append it last to
the defaults of your own board the same way. Ethernet support built in (as in `adau1961-esp32`)
costs another 18 KB, about 100 ms at 44.1 kHz. The client sets the
whole buffer aside when the stream starts and always keeps 32 KB free for Wi-Fi and the web UI. If
the buffer doesn't fit, it stays silent and logs `server buffer of ... ms doesn't fit into RAM`; it
starts on its own once enough memory is free (e.g. when Improv provisioning ends). DSP, Ethernet
and the UDP logger (when switched on in the web UI) lower the limits further. How these numbers were measured, and what each
RAM saving brought: [ram.md](ram.md).

On an **ESP32-S3 without PSRAM** the minimum-RAM build also adds `sdkconfig.defaults.minram.esp32s3`
by itself: the S3 defaults keep Wi-Fi, FreeRTOS and heap code in RAM for PSRAM boards, which costs
44 KB of buffer space without PSRAM. Largest buffer that played 3 out of 3 times right after a reset
(WT32-SC01 Plus built without PSRAM, web UI and Improv on, IDF 5.5.5). No safe value was measured
here; stay about 50 ms below:

| Stream (16 bit, stereo) | S3 defaults | S3 minimum RAM |
|---|---|---|
| FLAC 44.1 kHz | 775 ms | 1075 ms |
| FLAC 48 kHz | 700 ms | 1000 ms |
| PCM 44.1 kHz | 1000 ms | 1300 ms |
| Opus 48 kHz | 750 ms | – |

- PCM fits the largest buffer (no decoder memory) but needs about twice the network bandwidth of
  FLAC (1.4 Mbit/s at 44.1 kHz), and its network buffers take more RAM, so the limit is about the
  same in all three builds. FLAC is the best trade-off.
- Build with **Disable Opus support** (`CONFIG_SNAPCLIENT_DISABLE_OPUS`, menuconfig → Snapclient
  Configuration) if you don't stream Opus. The Opus decoder needs a much larger task stack; without
  it the client task needs 4 KB instead of 13 KB, which buys about 50 ms of buffer, and the firmware is
  about 90 KB smaller. A build without Opus rejects Opus streams with an error in the log.
- **Improv Wi-Fi provisioning** (on by default, also in the minimum-RAM build) holds about 7 KB,
  1.5 FLAC chunks or about 40 ms of audio, but only while it is needed: it ends 10 s after Wi-Fi
  has an IP address (about 17 s after boot), or 1 minute after the last Improv command if a browser
  is talking to it. Without a connection (no or wrong credentials) it keeps running. For a really
  minimal build turn it off (`CONFIG_ENABLE_WIFI_PROVISIONING`, menuconfig → Wifi Configuration) and
  enter the Wi-Fi name and password there instead; changing them then needs a new build.
