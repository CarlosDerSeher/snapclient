# Codebase

## Components

The snapclient task itself (server connection, message dispatch, decoding) is in `main/main.c`. Components that come from
elsewhere (component manager, submodules) are listed under [External dependencies](#external-dependencies).

- `audio_board`, `audio_hal`, `audio_sal`, `esp_peripherals`: taken from ESP-ADF v2.6, stripped
  down to what playback needs. ADF is not used otherwise: it shipped FLAC as a closed-source
  precompiled library, which made good multiroom sync impossible. The es8388 driver in `audio_hal`
  has three undocumented register writes commented out (they caused loud noise between I2S init
  and I2S enable).
- `custom_board`: generic board component for easy integration of DACs.
- `diagnostics`: heap, stack and sync diagnostics, crash info kept across resets, flash voltage
  check (see its [README](../components/diagnostics/README.md)).
- `dsp_processor`, `dsp_processor_settings`: audio processing (filters, EQ, bass boost, bi-amp)
  and its stored settings.
- `flac`: libFLAC as a submodule with RAM patches (see its
  [README](../components/flac/README.md)).
- `opus`: Opus decoder, full submodule.
- `improv_wifi`: Wi-Fi provisioning via [Improv Wi-Fi over serial](https://www.improv-wifi.com/).
- `libbuffer`: generic buffer abstraction.
- `libmedian`: median filter ([accabog/MedianFilter](https://github.com/accabog/MedianFilter)),
  used by the player's optional median time filter.
- `lightsnapcast`:
  - snapcast message parser, a port of bridadan's libsnapcast decode library;
  - player: sync and low-level I2S control;
  - `pcm_pool`: fixed pool of PCM chunks (IRAM first, then DRAM).
- `network_interface`: Wi-Fi and Ethernet setup and connection.
- `settings_manager`: settings stored in NVS.
- `snapserver_rpc`: JSON-RPC client for the snapserver control API (see its
  [README](../components/snapserver_rpc/README.md)).
- `stereo_pair`: stereo pair over the Wi-Fi TSF (see [sync.md](sync.md#stereo-pair-over-the-wi-fi-tsf)).
- `tas5805m_settings`: settings for the TAS5805M amplifier.
- `timefilter`: time filter, C port of [Resonate-Protocol/time-filter](https://github.com/Resonate-Protocol/time-filter).
- `ui_http_server`: web interface (settings, DSP, OTA, stereo pair, device info).
- `udp_logger`: logging through UDP, off by default (`CONFIG_ESP32_UDP_LOGGER_ENABLED` in
  menuconfig); open a terminal and run `nc -klu 9999` to see the logs
  ([AchimPieters/esp32-udp-logger](https://github.com/AchimPieters/esp32-udp-logger)).
- `protocol`, `rtprx`, `websocket`, `websocket_if`: from the original repository (an interface
  protocol for an amplifier evaluation board, an RTP receiver, a websocket server); nothing uses
  them today.

## External dependencies

Three ways, depending on where the code comes from. Components from the ESP Component Registry
go through the component manager; outside source code that needs our own build files or patches
is a submodule.

- **IDF component manager** (`main/idf_component.yml`): downloaded from the
  [ESP Component Registry](https://components.espressif.com/) at the first build into
  `managed_components/`. Versions are pinned exactly in the manifest; `dependencies.lock` is not
  in git because it also records the target and IDF version, which differ between builds.
  - `espressif/esp-dsp` 1.8.2: DSP library used by `dsp_processor`.
  - `espressif/mdns` 1.15.1: mDNS for finding the snapserver and announcing the device, used
    by `network_interface` and `udp_logger`.
- **Git submodules** (`.gitmodules`, `git clone --recursive` or `git submodule update --init`):
  - `components/flac/flac`: [xiph/flac](https://github.com/xiph/flac), patched at build time.
  - `components/opus/opus`: [xiph/opus](https://github.com/xiph/opus).
  - `components/improv_wifi/Improv-WiFi-Library`: [jnthas/Improv-WiFi-Library](https://github.com/jnthas/Improv-WiFi-Library).
  - `components/udp_logger`: [CarlosDerSeher/esp32-udp-logger](https://github.com/CarlosDerSeher/esp32-udp-logger),
    a fork of [AchimPieters/esp32-udp-logger](https://github.com/AchimPieters/esp32-udp-logger). Its own
    `idf_component.yml` is only for publishing it to the registry; here it is used as a submodule.
- **Copied into the tree**: the ESP-ADF parts (`audio_board`, `audio_hal`, `audio_sal`,
  `esp_peripherals`), `libmedian`, `timefilter` (C port) and `websocket`.

Updates: Dependabot (`.github/dependabot.yml`) opens monthly PRs for new submodule commits, and
the `check_dependencies` workflow opens an issue once a month when a pinned registry component
has a newer version (`.github/scripts/check_idf_components.py` runs locally too). Neither changes
code by itself: update, then build all envs.

## How a stream is played

The snapclient front end handles the communication with the server. After a successful hello
handshake it dispatches the messages from the server, normally in this order:

- `SERVER_SETTING`: volume, mute state, playback delay etc.
- `CODEC_HEADER`: sets up the decoder (FLAC, Opus or PCM), sample rate, channels and bits per
  sample.
- `WIRE_CHUNK`: coded audio data; the chunk duration is computed after decoding from the codec
  header.
- `TIME`: ping-pong messages that track the time difference between server and client.

Each `WIRE_CHUNK` carries a timestamp in server time. With `TIME` and `SERVER_SETTING` the client
knows when to play it: a buffer whose length covers the playback delay, network jitter and the
DAC-to-speaker delay (set through `SERVER_SETTING`).

The front end (`main/main.c`) decodes each chunk into a slot of a fixed PCM pool
(`lightsnapcast/pcm_pool.c`, no heap allocation while playing) and queues it for the player task
(`lightsnapcast/player.c`) with its server timestamp. The DSP filters run at decoding
(`dsp_processor_worker()`); the software volume too for flows with filters (it gives them
headroom), while for the Stereo flow the decoder flags the chunk (`softVolume`) and the player
scales it right before playing it, so a volume change isn't delayed by the buffer. The time difference to the server comes
from the `TIME` messages through a time filter (`timefilter`); a stereo pair follower takes it
from its leader instead. Playback starts on silence (zero padding), so the first audio frame
lands at its exact time; after that the player knows when each frame leaves the I2S pin from the
I2S DMA callbacks. Small errors are corrected by dropping or repeating a single frame: a drift
term spreads these at the rate the clocks differ, and a band (48/32 µs) catches the rest. Large
errors (a stall, a clock jump) trigger a hard resync, which starts playback over. The sync
follows the behaviour of badaix's original Snapcast clients. Measurements are in
[sync.md](sync.md).
