# Snapcast client for ESP32

### Synchronous Multiroom audio streaming client for [Snapcast](https://github.com/badaix/snapcast) ported to ESP32

## Feature list
- FLAC, OPUS and PCM decoding currently supported
- Wifi setup from menuconfig
- WiFi provisioning via [ImprovWifi via Serial](https://www.improv-wifi.com/) (e.g. via [this link](https://web.esphome.io/))<br>
  Ensure your browser supports this, Chrome or Edge will handle serial communication just fine.
- Auto connect to snapcast server on network
- Buffers ~950 ms on Wroom modules (FLAC 44.1 kHz, ~1000 ms without Opus or with the minimum-RAM build), see [Boards without PSRAM](#boards-without-psram)
- Buffers more than enough on Wrover modules
- Multiroom sync delay controlled from Snapcast server (user has to ensure not to set this too high on the server)
- DSP / EQ functionality configurable through menuconfig and partly controllable through HTTP server running on ESP client (work in progress)

## Description
I have picked up the work from [bridadan](https://github.com/bridadan/libsnapcast) and [jorgenkraghjakobsen](https://github.com/jorgenkraghjakobsen/snapclient)
towards a ESP32 Snapcast client. It is a full featured snapcast client which
supports the codecs FLAC, OPUS and PCM 16bit audio streams with sample rates
up to 48Khz maybe more, I didn't test.

Please check out the task list and feel free to fill in.

I dropped the usage of ADF completely but copied stripped down, needed components to this project (using <b>ESP-ADF v2.6</b>).
This was necessary because ADF was using flac in closed source precompiled library
which made it impossible to get good results for multiroom syncing.

### Codebase

The codebase is split into components and build on <b>ESP-IDF v5.5.5</b> (tested with v5.5.5; v5.5.1 has a Wi-Fi driver bug that delays time sync requests after a playback). The PlatformIO
builds (`platformio.ini`) use espressif32 6.13.0, which bundles ESP-IDF v5.5.3: no PlatformIO release ships v5.5.5,
the next ones are on ESP-IDF 6. v5.5.3 doesn't have that Wi-Fi bug. I still
have some refactoring on the todo list as the concept has started to settle and
allow for new features can be added in a structured manner. In the code you
will find parts that are only partly related features and still not on the task
list. Also there is a lot of code clean up needed, as there is quite some dead code too.

Components
 - audio-board : taken from ADF, stripped down to strictly necessary parts for playback
 - audio-hal : taken from ADF, stripped down to strictly necessary parts for playback
   * additional modification: es8388 driver was changed to remove a noise bug introduced by ADF upstream.
 - audio-sal : taken from ADF, stripped down to strictly necessary parts for playback
 - custom_board : generic board component to support easy integration of DACs
 - dsp_processor : Audio Processor, low pass filters, effects, etc.
 - esp-dsp : Submodule to the ESP-ADF done by David Douard
 - esp-peripherals : taken from ADF, stripped down to strictly necessary parts for usage with Lyrat v4.3
 - flac : flac audio encoder/decoder full submodule
 - opus : Opus audio coder/decoder full submodule
 - libmedian: Median Filter implementation. Many thanks to [accabog](https://github.com/accabog/MedianFilter)
 - libbuffer : Generic buffer abstraction
 - lightsnapcast :
   * snapcast module, port of @bridadan scapcast packages decode library
   * player module, which is responsible for sync and low level I2S control
 - protocol :
 - rtprx : Alternative RTP audio client UDP low latency also opus based
 - websocket :
 - websocket_if :
 - improv_wifi : WiFi provisioning via [ImprovWifi via Serial](https://www.improv-wifi.com/)
 - network_interface : init code for wifi module and AP connection and ethernet init code
 - ui_http_server : work in progress control interface for DSP functions
 - udp_logger: Logging submodule through UDP, off by default (enable `CONFIG_ESP32_UDP_LOGGER_ENABLED` in menuconfig). Then open a terminal and `nc -klu 9999` to see the logs. Many thanks to [AchimPieters](https://github.com/AchimPieters/esp32-udp-logger) 

The snapclient functionality are implemented in a task included in main - but
should be refactored to a component at some point.

I did my own syncing implementation which is different than jorgenkraghjakobsen's
approach in the original repository, at least regarding syncing itself. I tried to
replicate the behavior of how badaix did it for his original snapclients.

The snapclient frontend handles communication with the server and after
successfull hello handshake it dispatches packages from the server.
Normally these packages contain messages in the following order:

 - SERVER_SETTING : volume, mute state, playback delay etc
 - CODEC_HEADER : Setup client audio codec (FLAC, OPUS, OGG or PCM) bitrate, n
   channels and bits per sample
 - WIRE_CHUNK : Coded audio data, also I calculate chunk duration here after
   decoding is done using received CODEC_HEADER parameters
 - TIME : Ping pong time keeping packages to keep track of time diff from server
   to client

Each WIRE_CHUNK of audio data comes with a timestamp in server time and clients
can use information from TIME and SERVER_SETTING messages to determine when playback
has to be started. We handle this using a buffer with a length that compensate for
playback-delay, network jitter and DAC to speaker (determined through SERVER_SETTING).

In this implementation I have separated the sync task to a backend on the other
end of a freeRTOS queue. Now the front end just needs to pass on the decoded audio
data to the queue with the server timestamp and chunk size. The backend reads
timestamps and waits until the audio chunk has the correct playback-delay
to be written to the DAC amplifer speaker through i2s DMA. When the backend pipeline
is in sync, any offset gets corrected by inserting a single sample every chunk_ms,
which is determined by the server.


### Hardware
You will need an ESP32 or ESP32-S2 and an I2S DAC. For pinout see the default config options in menuconfig (Audio Board).

### GPIO12 and the flash voltage (ESP32)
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

### Boards without PSRAM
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
and the UDP logger lower the limits further.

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

## Installation

Clone this repo:
```
git clone https://github.com/CarlosDerSeher/snapclient
cd snapclient
```

Update third party code (opus, flac, esp-dsp, improv_wifi):
```
git submodule update --init
```
Copy one of the template sdkconfig files and rename it to sdkconfig...

...on Linux:
```
cp sdkconfig_lyrat_v4.3 sdkconfig
```

...on Windows:
```
copy sdkconfig_lyrat_v4.3 sdkconfig
```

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
  ./install.sh esp32
  . ./export.sh
  ```

### Snapcast ESP Configuration (Non-Docker-Linux and Windows)

Configure your platform:

```
idf.py menuconfig
```

<a name="config"></a>
Choose configuration options to match your setup
  - <b>Audio HAL :</b> Choose your audio board
    - Lyrat (4.3, 4.2)
    - Lyrat TD (2.2, 2.1)
    - Lyrat Mini (1.1)
    - KORVO DU1906
    - ESP32-S2 Kaluga (1.2)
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
  - <b>ESP32 DSP processor config :</b>
    - DSP flow : Choose between Stereo, Bassboost, Bi-amp or Bass/Treble EQ. You can further configure it on the ESP web interface/
    - Use asm version of Biquad_f32 : Optimized version of the DSP algorithm only for ESP32. Don't work on ESP32-S2
    - Use software volume : Handle snapcast volume in the ESP. Activate this if your DAC do not provide a volume control (no I2C like PCM5102A or MAX98357)
  - <b>WiFi Configuration :</b>
    - WiFi Provisioning : Use Improv WiFi (e.g. via [this link](https://web.esphome.io/) on a supported browser)
    - SSID : The SSID to connect to or the provisioning SSID.
    - Password : The password of your WiFi network or the provisioning network.
    - Maximum retry: Use 0 for no limit.
  - <b>Snapclient configuration :</b>
    - Use mDNS : The client will search on the network for the snapserver automatically. Your network must support mDNS.
    - Snapserver host : IP address of the server if mDNS is disabled or the mDNS resolution fails.
    - Snapserver port :  Port of your snapserver, default is 1704.
    - Snapclient name : The name under which your ESP will appear on the Snapserver.
    - HTTP Server Setting : The ESP creates a basic webpage. You can configure the port to view this page and configure the DSP.


### Compile and flash
```
idf.py build flash monitor
```

### Merge bin to flash at 0x0 with web.esphome.io

```
esptool.py --chip esp32  merge_bin -o merged.bin --flash_size 4MB --flash_freq 80m 0x1000 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin 0xd000 build/ota_data_initial.bin 0x10000 build/snapclient.bin 0x370000 build/storage.bin
```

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
   the right file.
4. Click **Upload Firmware** and wait. After the restart the page confirms that
   the new firmware is running (or reports that the device rolled back to the
   previous one).

The tab is available when `CONFIG_SNAPCLIENT_WEB_OTA` is enabled (default).

### Using the command line

On a linux box:

```
cd snapclient
idf.py build
curl --data-binary @build/snapclient.bin http://snapclient.local/api/ota/upload
```

If HTTP authentication is enabled (`CONFIG_HTTP_AUTH_ENABLE`), add
`-u <username>:<password>`. Use the port set in `CONFIG_WEB_PORT` if it is not 80.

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
Open work, sorted by priority, is in [TODO.md](TODO.md).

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
