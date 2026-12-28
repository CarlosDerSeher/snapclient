# Snapcast client for ESP32

### Synchronous Multiroom audio streaming client for [Snapcast](https://github.com/badaix/snapcast) ported to ESP32

## Feature list
- FLAC, OPUS and PCM decoding currently supported
- Wifi setup from menuconfig
- WiFi provisioning via [ImprovWifi via Serial](https://www.improv-wifi.com/) (e.g. via [this link](https://web.esphome.io/))<br>
  Ensure your browser supports this, Chrome or Edge will handle serial communication just fine.
- Auto connect to snapcast server on network
- Buffers ~950 ms on Wroom modules (FLAC 44.1 kHz, ~1000 ms without Opus or with the minimum-RAM build), see [Boards without PSRAM](doc/hardware.md#boards-without-psram)
- Buffers more than enough on Wrover modules
- Multiroom sync delay controlled from Snapcast server (user has to ensure not to set this too high on the server)
- Stereo pair (off by default, `CONFIG_SNAPCLIENT_STEREO_PAIR`): a follower board takes its clock from a leader on the same Wi-Fi AP, within a few µs, see [doc/sync.md](doc/sync.md#stereo-pair-over-the-wi-fi-tsf)
- Network log for troubleshooting (UDP logger, off by default, ~13 KB of RAM while on): switch it on in the web UI under General (applies after a restart), then read the log on a PC with:
  ```
  nc -klu 9999
  ```
- DSP / EQ functionality configurable through menuconfig and partly controllable through HTTP server running on ESP client (work in progress)
- Hardware buttons (`CONFIG_SNAPCLIENT_BUTTONS`, off by default) for volume and mute; a local change is reported to the server, so every snapcast app shows it, see [doc/hardware.md](doc/hardware.md#buttons)

## Description
A full featured Snapcast client for the ESP32. It plays FLAC, Opus and PCM streams with 16 bit
stereo (other formats are rejected, the client then stays idle); sample rates from 16 to 48 kHz were tested (see [DAC group delays](doc/sync.md#dac-group-delays)
and [Boards without PSRAM](doc/hardware.md#boards-without-psram)).

Open work is in [TODO.md](TODO.md); feel free to pick something up.

### Codebase

Built with <b>ESP-IDF v5.5.5</b> (v5.5.1 has a Wi-Fi driver bug that delays time sync requests after a playback). The PlatformIO
builds (`platformio.ini`) use espressif32 6.13.0, which bundles ESP-IDF v5.5.3: no PlatformIO release ships v5.5.5,
the next ones are on ESP-IDF 6. v5.5.3 doesn't have that Wi-Fi bug.

The code is split into components. The snapclient task (server connection, decoding) is in
`main/main.c`, the player (sync and I2S) in `components/lightsnapcast`. [doc/codebase.md](doc/codebase.md)
lists the components and describes how a stream is received and played.

### Hardware
You need an ESP32, ESP32-S2 or ESP32-S3 and an I2S DAC. For the pinout see the default config
options in menuconfig (Audio Board). Details: [doc/hardware.md](doc/hardware.md).

- **GPIO12 (ESP32):** anything that pulls GPIO12 high at reset (e.g. I2C SDA with a pull-up, as on
  the ADAU1961 board) switches a 3.3 V flash to 1.8 V, and the board crashes at random. Keep
  GPIO12 free, or burn the flash voltage eFuse: see
  [GPIO12 and the flash voltage](doc/hardware.md#gpio12-and-the-flash-voltage-esp32).
- **No PSRAM (e.g. ESP32-WROOM):** set the server buffer (`buffer` in `/etc/snapserver.conf`) to
  at most **950 ms** for FLAC 44.1 kHz (1000 ms without Opus or with the minimum-RAM build). Other
  codecs, the ESP32-S3 and how to get more: [Boards without PSRAM](doc/hardware.md#boards-without-psram).

## Installation

Clone this repo with its submodules (flac, opus, Improv, UDP logger):
```
git clone --recursive https://github.com/CarlosDerSeher/snapclient
cd snapclient
```
In an existing clone, `git submodule update --init` fetches them. The configuration comes from
the board defaults, see [Snapcast ESP Configuration](#snapcast-esp-configuration-non-docker-linux-and-windows).

### ESP-IDF environment setup (required for configuration, compiling and flashing)
- <b>If you're on Windows :</b> Install [ESP-IDF v5.5.5](https://github.com/espressif/esp-idf/releases/tag/v5.5.5) locally ([More info](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/get-started/windows-setup-update.html)).
- <b>If you're on Linux (docker) :</b> Use the image for ESP-IDF by following [docker build](doc/docker_build.md) doc (you won't need any of the remaining commands/steps below up until the <b>Test</b> section then) 
- <b>If you're on Linux :</b> follow [official Espressif](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/get-started/linux-macos-setup.html) instructions

  For debian based systems you'll need to do the following:
  ```
  sudo apt-get install git wget flex bison gperf python3 python3-pip python3-venv cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0
  mkdir -p ~/esp
  cd ~/esp
  git clone -b v5.5.5 --recursive https://github.com/espressif/esp-idf.git
  cd ~/esp/esp-idf
  ./install.sh esp32,esp32s2,esp32s3
  . ./export.sh
  ```
  `install.sh` only installs the tools for the chips you list; these are the three this project
  supports. Add one later by running `./install.sh` again with it.

### Snapcast ESP Configuration (Non-Docker-Linux and Windows)
Apply your board's defaults and choose the chip (`esp32`, `esp32s2` or `esp32s3`), here for the
LyraT 4.3:

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults_psram;sdkconfig.defaults.espressif-lyra-t-43" set-target esp32
```

The list of files for each board is in [platformio.ini](platformio.ini) (`SDKCONFIG_DEFAULTS`).
Then change what you need (Wi-Fi, server, DSP, pins) with `idf.py menuconfig`. How the defaults
work and all options: [doc/configuration.md](doc/configuration.md).

### Compile and flash
```
idf.py build flash monitor
```

### Merge bin to flash at 0x0 with web.esphome.io

```
idf.py merge-bin -o merged.bin
```
This writes `build/merged.bin` with the addresses, flash settings and chip of your build. Flash
it at offset 0x0.

## Test
Setup a snapcast server on your network

On a linux box:

Install [Snapcast](https://github.com/badaix/snapcast) and start the server. You won't need the following command if you installed it as a service.

    ./snapserver

Pipe some audio to the snapcast server fifo

    mplayer http://ice1.somafm.com/secretagent-128-aac -ao pcm:file=/tmp/snapfifo -af format=s16LE -srate 48000

Test the server config on other known platform

    ./snapclient  from the snapcast repo

Android : snapclient from the app play store

## Device password

Changing anything over the web interface needs the device password; pages and status are
readable without it. After flashing no password is set: the page asks for one when it opens,
together with a **setup code**. This works in the first 10 minutes after power-on (restart the
client if that has passed). Where the code comes from depends on how you set up the client:

| Your case | Way to the password | USB needed |
|---|---|---|
| New client, Wi-Fi setup with Improv | Open the client with the link that Improv shows: the code is filled in | Yes, already connected |
| Any other client you can connect to USB, also one updated over the air from a version without the password | The client prints a random code on its serial console at every start (115200 baud, e.g. `idf.py monitor`) | Once |
| Client you can only update over the air | Build the firmware with a setup code of your own: `CONFIG_SNAPCLIENT_WEB_AUTH_SETUP_CODE` (menuconfig → Web UI device password). Only for your own builds: the code can be read from the image | No |
| Several clients of your own, first flash | Store one password on all of them with `tools/web_auth.py provision --shared`: no setup code, and it survives a factory reset. It replaces all saved settings | Yes |
| Products | A random password per device: `tools/web_auth.py provision` | Yes, at the factory |

Ready-made firmware always uses the random code. An update keeps a password that is already set.
How each way works: [components/web_auth/README.md](components/web_auth/README.md#first-password).

A login ends after 30 minutes without a change, when the browser tab is closed or when the client
restarts. Every tab logs in by itself, also a duplicated one. The password is never sent over the
network (SRP login), and nobody can change a request on the way. A new password and the
amplifier settings are encrypted. Simple settings such as the name, the server, a static IP
address or the DSP values are part of the request's address and can be read on the network.

Use the web interface only in a network you trust, not in a public or guest Wi-Fi: the page
itself comes over plain HTTP, so someone who can change the traffic could send a fake one.

**Factory reset** (General Settings, needs the password) erases all settings, the Wi-Fi
credentials and the password and restarts. Before you give a board away, erase its flash over
USB instead: the reset leaves old data readable in the flash (erasing also removes a factory
password). For a forgotten password, boards with a free button can do the same by holding it
for 10 s (`CONFIG_SNAPCLIENT_FACTORY_RESET_BUTTON`, `CONFIG_SNAPCLIENT_FACTORY_RESET_GPIO`, off
by default); without one, erase the flash over USB. Details and the protocol:
[components/web_auth/README.md](components/web_auth/README.md).
`CONFIG_SNAPCLIENT_WEB_AUTH` turns it off (anyone on the network can then change settings).

## OTA update
Update your client(s) over the air.

>Note:<br>
>In commits [98c439d](https://github.com/CarlosDerSeher/snapclient/commit/98c439d) and [4fcf3a6](https://github.com/CarlosDerSeher/snapclient/commit/4fcf3a6) the partition table has been altered,
so there is a chance that systems running versions of the Firmware < v0.0.3 (before 2025-12-28 22:58:54) will encounter troubles during OTA upgrade. In tests we found OTA
works without any issues but it hasn't been tested for every possible hardware combination. So be prepared to flash using serial connection if
something goes sideways.

The firmware image to upload is `build/snapclient.bin` (after `idf.py build`).
Playback stops during the update and the client restarts with the new
firmware afterwards. If the upload fails or is cancelled, the old firmware
keeps running.

### Using the web interface

1. Open the client's web interface in a browser: `http://snapclient.local/`
   (or the client's IP address).
2. Go to the **OTA Update** tab. It shows the firmware that is currently running.
3. Select the `.bin` file. The page shows the version, build date and SHA256
   of the selected image next to the running one, so you can check you picked
   the right file. It also shows the board name (`CONFIG_SNAPCLIENT_BOARD_NAME`)
   and asks before uploading a file for another board.
4. Click **Upload Firmware** and wait. After the restart the page confirms that
   the new firmware is running (or reports that the device rolled back to the
   previous one, and why).

The new firmware is kept only if it gets a network connection within a minute, its web interface
starts and the DAC answers on I2C. Otherwise the client goes back to the previous firmware by
itself. DACs without I2C (PCM5102A, MAX98357, PT8211) can't be checked, and neither can the I2S
pins: with a wrong one there is no sound. If the DAC already didn't answer before the update, it
isn't checked.

The tab is available when `CONFIG_SNAPCLIENT_WEB_OTA` is enabled (default).

### Using the command line

On a linux box:

```
cd snapclient
idf.py build
SNAPCLIENT_WEB_PASSWORD='device password' tools/web_auth.py ota snapclient.local build/snapclient.bin
```

`tools/web_auth.py` needs `pip install cryptography`. Built without the device password
(`CONFIG_SNAPCLIENT_WEB_AUTH` off), plain `curl --data-binary @build/snapclient.bin
http://snapclient.local/api/ota/upload` works too. Add `:PORT` to the host if
`CONFIG_WEB_PORT` is not 80.

Replace `snapclient.local` with your clients IP address. If you have multiple clients you could use the Android or Web App to find out your clients IPs.

>Note:<br>
>Firmware released before the web interface upload still runs the old OTA server on port 8032.
>Update such a client once with `curl snapclient.local:8032 --data-binary @- < build/snapclient.bin`,
>afterwards use the web interface or `/api/ota/upload`.

## Contribute

You are very welcome to help and provide [Pull
Requests](https://docs.github.com/en/github/collaborating-with-issues-and-pull-requests/about-pull-requests)
to the project. Use [develop](https://github.com/CarlosDerSeher/snapclient/tree/develop) branch for your PRs as this is the place where new features will go.
Looking for something to work on? See [TODO.md](TODO.md).

We strongly suggest you activate [pre-commit](https://pre-commit.com) hooks in
this git repository before starting to hack and make commits.

Assuming you have `pre-commit` installed on your machine (using `pip install
pre-commit` or, on a debian-like system, `sudo apt install pre-commit`), type:

```
:~/snapclient$ pre-commit install
pre-commit installed at .git/hooks/pre-commit
```

Then on every `git commit`, a few sanity/formatting checks will be performed.


## Task list
Open work, sorted by priority, is in [TODO.md](TODO.md). Measurements and results of finished
work: [doc/ram.md](doc/ram.md) (RAM), [doc/network.md](doc/network.md) (dead link detection, AP
selection), [doc/sync.md](doc/sync.md) (sync, DAC delays, stereo pair).

## Known issues
- **Slow Wi-Fi while playing, mostly at 48 kHz, on boards with the codec's MCLK on GPIO0.** By
  default the I2S clock comes from a PLL through a fractional divider, which gives a jittery MCLK.
  On the ESP32-LyraT 4.3 that MCLK disturbs the board's own Wi-Fi: at 48 kHz the ping went from
  2 ms to 50-700 ms and the client resynced dozens of times. Taking the clock from the audio PLL
  instead (**Use the APLL as I2S clock**, `CONFIG_SNAPCLIENT_I2S_CLK_APLL`, menuconfig → Audio
  Board) fixes it; the LyraT 4.3 defaults turn it on. It depends on the board layout, so it is off
  elsewhere (on the ADAU1961 board it moved playback ~300 µs later). The other board configs with
  MCLK on GPIO0 are LyraT 4.2, LyraT-Mini, AI-Thinker ES8388, Muse Luxe and Korvo DU1906: if your
  board's Wi-Fi gets slow or it resyncs a lot only while playing, try the option and please open an
  issue, so its defaults can be changed.
- The ADF introduced a bug in `components/audio_hal/driver/es8388/es8388.c` which results in loud noise between i2s channel initialization and i2s enabling. The issue was caused by three lines setting undocumented registers. This was fixed by a simple hack in this repo: we modified the file to comment out these lines.
- There is a hacky `ensure_noiseless` function in `player.c`, that streams silence for a short period of time, once. It was originally added to fix the aforementioned noise issue. It remains in the codebase (although the es8388 driver is fixed now) because it prevents random clicks and pops during playback, especially when `PLAYER: pcm chunk queue not created` messages occur. The root cause of the clicks and the reason why this hack works are currently unknown.

## Credits
This client builds on the work of others:

- [badaix](https://github.com/badaix/snapcast): Snapcast; the sync follows his original clients.
- [bridadan](https://github.com/bridadan/libsnapcast): libsnapcast, the base of the message parser.
- [jorgenkraghjakobsen](https://github.com/jorgenkraghjakobsen/snapclient): the original ESP32
  snapclient this project grew from.
- [Espressif](https://github.com/espressif/esp-adf): ESP-ADF, whose board, HAL and peripheral
  components are copied here.
- [accabog](https://github.com/accabog/MedianFilter): median filter.
- [AchimPieters](https://github.com/AchimPieters/esp32-udp-logger): UDP logger.
- [Resonate-Protocol](https://github.com/Resonate-Protocol/time-filter): time filter.
- [Xiph.Org](https://xiph.org/): FLAC and Opus.

Contributors (from the git history): Manuel Blatt, luar123, raul, Andriy Malyshenko,
William Floyd, Norman Alié, aliask, bg nerilex, craigmillard86, majoreffort, Alex Yao,
Alexandre Thomazo, BerlinJoker, Christopher Brenberg, David Douard, DerPicknicker, LeoSum8, Ondra,
Sturi2011, matmemo, sneu14, unknown0816, vimist. Thank you!
