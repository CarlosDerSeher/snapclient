# Configuration

Details for the short [configuration](../README.md#snapcast-esp-configuration-non-docker-linux-and-windows) section of the README.

## Start from your board's defaults
Every supported board has a defaults file (`sdkconfig.defaults.<board>`). Apply it together with
the common defaults and choose the chip in one step:

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults_psram;sdkconfig.defaults.espressif-lyra-t-43" set-target esp32
```

- The files are applied in order, later ones win: `sdkconfig.defaults` (common), then
  `sdkconfig.defaults_psram` if the board has PSRAM, then the board file. Optional at the end:
  `sdkconfig.defaults.minram` (boards without PSRAM, largest buffer) or `sdkconfig.defaults.debug`.
- `set-target` is `esp32`, `esp32s2`, `esp32s3` or `esp32c6`; for an S2/S3 IDF adds
  `sdkconfig.defaults.esp32s2` / `sdkconfig.defaults.esp32s3` by itself.
- The exact list for each board is in [platformio.ini](../platformio.ini): the env's
  `SDKCONFIG_DEFAULTS` and `board_build.mcu` (the chip). With PlatformIO you can just run
  `pio run -e <env> -t upload` instead.
- `set-target` starts a new `sdkconfig` (the old one is kept as `sdkconfig.old`). Defaults are only
  applied when there is no `sdkconfig`, so run this again to switch boards, not just `build`.

No defaults file for your board? Start with `idf.py set-target esp32` (only the common defaults)
and set the board up in menuconfig.

## Customize with menuconfig
Then change what you need on top of the defaults (Wi-Fi, server, DSP, pins):

```
idf.py menuconfig
```

Configuration options:
  - <b>Audio HAL :</b> Choose your audio board
    - Lyrat (4.3, 4.2)
    - Lyrat TD (2.2, 2.1)
    - Lyrat Mini (1.1)
    - KORVO DU1906
    - ESP32-S2 Kaluga (1.2)
    - ESP32-S3-Korvo-2 (v3), ESP32-S3-Korvo-2L (v1), ESP32-S3-BOX, ESP32-S3-BOX-Lite (only for the ESP32-S3)
    - ESP32-C6-DevKit with an ES8311 codec board (only for the ESP32-C6)
    - ESP-AI-Thinker-ES8388 (2.2)
    - RaspiAudio Muse Luxe (v2)
    - Or a custom board
  - <b>Custom Audio Board :</b> Configure your DAC and GPIO
    - DAC Chip :
      - TI PCM51XX/TAS57XX DAC (PCM51XX are stereo DAC in TSSOP package and TAS57XX are class-D amp in HTSSOP package. Both have i2s input and i2c control)
      - TI PCM5102A DAC (Very basic stereo DAC WITHOUT i2c control)
      - TI TAS5805M DAC
      - Infineon MA120X0 (High power class-D amp in QFN package)
      - Analog Devices ADAU1961 (Stereo DAC with multiple analog inputs in LFCSP package)
      - Analog Devices MAX98357 (Very popular basic mono AMP without i2c control)
      - Princton Technology PT8211
    - DAC I2C control interface : Choose GPIO pin of your I2C line and address of the DAC. If your DAC doesn't support I2C (PCM5102A or equivalent), set them to -1.
    - I2C master interface : GPIO pin of your DAC I2S bus.
    - DAC interface configuration : Configure specific GPIO for your DAC functionnalities. Use `?` to have more info.
  - <b>Board name :</b> Name of your board. The web interface shows it for the running firmware and for the file selected for an OTA update, and asks before uploading a file for another board. It is also announced on the network, see [mDNS](#mdns). The board defaults set it; change it when you change the pins for your own board. Nothing else depends on it.
  - <b>ESP32 DSP processor config :</b>
    - DSP flow : Choose between Stereo, Bassboost, Bi-amp or Bass/Treble EQ. You can further configure it on the ESP web interface/
    - Use software volume : Handle snapcast volume in the ESP. Activate this if your DAC do not provide a volume control (no I2C like PCM5102A or MAX98357)
  - <b>WiFi Configuration :</b>
    - WiFi Provisioning : Use Improv WiFi (e.g. via [this link](https://web.esphome.io/) on a supported browser)
    - SSID, Password : The network to connect to (only without WiFi Provisioning). The login already saved on the board is tried first, then this one; the two take turns until one works. This login replaces the saved one only after it got an IP address, so an OTA update with a wrong or missing login doesn't take a board offline. The default `myssid` and an empty SSID are never tried.
    - Replace the saved WiFi login with this one : Try the SSID and password above first, to move a board to another network while the old one still works. The saved login stays as the fallback until the new one works.
    - Maximum retry: Failed attempts per login before giving up. Use 0 (default) for no limit.
  - <b>Snapclient configuration :</b>
    - Use mDNS : The client will search on the network for the snapserver automatically. Your network must support mDNS.
    - Snapserver host : IP address of the server if mDNS is disabled or the mDNS resolution fails.
    - Snapserver port :  Port of your snapserver, default is 1704.
    - Snapclient name : The name under which your ESP will appear on the Snapserver. The router lists the board under the same name. The default name is the same on every board of a model, so the router gets it with the end of the MAC address, for example `amped-esp32s3-plus-83a1b2`; so do names over 32 characters, which are cut. Give each board a different name: if two have the same one, looking up the name may find the wrong board.
    - HTTP Server Setting : The ESP creates a basic webpage. You can configure the port to view this page and configure the DSP.

## mDNS

The board announces its web interface as `_http._tcp`. The TXT records of the service tell apps which web servers are snapclients, without a request:

| Key | Value |
| --- | --- |
| `project` | always `snapclient` |
| `version` | firmware version, as in `/api/ota/status` |
| `name` | hostname of the board |
| `board` | board name, as in `/api/ota/status`; left out if none is set |

Older firmware has no TXT records: if `project` is missing, ask the board with `GET /api/ota/status`. Ignore keys you don't know. The records can be read without the web login. Don't rely on the service's instance name: all boards use the same one, so mDNS adds a number to it.
