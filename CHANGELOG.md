# Changelog

## Unreleased

Changes since v0.1.0-rc2.

### Upgrading

- **`?backend=` in the address of the web UI** is gone. To work on the pages without flashing,
  start `tools/webui_dev.py BOARD` and open `http://localhost:8000/`.
- **Olimex ESP32-POE:** its defaults file now holds only the board's own settings. A new build finds
  the server with mDNS (it was a fixed 192.168.5.4), sets up Wi-Fi with Improv and is named
  "Olimex-ESP32-POE" (was "Oli"). Settings saved on the board stay.

### Added

- **`idf.py merged-bin`** writes two files named after version, chip and board: the whole firmware in
  one file, to flash at 0x0, and one ending in `-ota.bin` for OTA updates. `idf.py merge-bin` works
  as before.
- **New boards**, not tried on hardware yet: ESP32-S3-Korvo-2 v3, ESP32-S3-Korvo-2L v1, ESP32-S3-BOX,
  ESP32-S3-BOX-Lite and the ESP32-C6-DevKit with an ES8311 codec board. Only the speaker output is
  used, not the display, microphones or keys. If you have one, please report whether it plays.
- **Status LEDs** for play, idle and mute on GPIOs of your choice, for all boards, off by default
  (menuconfig → Audio Board → Status LEDs) (#294).

### Changed

- **Buttons:** their menu is now in the main menu of menuconfig, not under "Component config". The
  option names are the same.
- **Opus on boards with PSRAM** needs less CPU: the decoder's memory (26 KB) is now in internal RAM
  if 32 KB stay free there, otherwise in PSRAM as before.
- **Sync corrections** no longer click: the frame that is dropped or added every few seconds is
  spread over a whole chunk (26 ms with FLAC).

### Fixed

- **Slow Wi-Fi after a restart on ESP32 boards with an MCLK pin:** after a restart by software (web
  UI, OTA update, crash) the pin kept putting out a clock until the next playback. On the
  ESP32-LyraT 4.3 this cut the Wi-Fi to about 2 Mbit/s, and with other traffic it often didn't
  start playing.
- **OTA update:** the board and the web page refuse a file made for flashing at 0x0 (`idf.py
  merged-bin` or `merge-bin`). On the ESP32-S3 it could pass as a valid firmware.
- **Single-core chips** (ESP32-S2): the firmware no longer crashes right after the start. The player
  and the client task were pinned to core 1, which these chips don't have.
- **IPv6 builds** (`CONFIG_SNAPCLIENT_CONNECT_IPV6`) connect over IPv4 if no server has an IPv6 address
  or it can't be reached; before, they never found an IPv4-only server. On Wi-Fi they can now connect
  over IPv6 at all. They get a global address of their own, so they also reach a server behind a
  router. The play/pause/next/previous buttons work while connected over IPv6, if the server was found
  with mDNS and has an IPv4 address too. With the stereo pair built in, IPv4 is tried first, because
  the pair needs it. In a network without IPv4, a web update is no longer rolled back after a minute.
- **Ethernet:** the client no longer connects while Ethernet is still taking over from Wi-Fi. That
  connection was cut again at once and could delay the first playback after a start. With a cable to a
  network without a DHCP server, it waited forever and never played; now it uses Wi-Fi after 10 s.
- **Opus from a 44.1 kHz source** plays. Snapserver then sends packets of 20 and 10 ms in turn, and
  the client restarted the playback at each change. The same goes for a `chunk_ms` of e.g. 30 or 50 ms.
- **FLAC with a longer `chunk_ms`** on the server (60 ms and more) no longer leaves boards without
  PSRAM silent. The decoder reads straight from the network, which also frees 4.7 KB of RAM.
- **Web UI:** the tabs of the start page, the EQ, the running firmware and the stereo pair page
  load again by themselves when the board dropped the connection, as the other pages did
  already. Until now they stayed hidden or showed an error until a reload.
- **DAC page:** a slider moved less than 0.3 s before leaving the page is saved, and the refresh
  row fits on a phone.
- **DSP page:** a slider moved just before the mode is changed is saved in the old mode, not in
  the new one. Switching back to a mode shows the values set there, not those from when the page
  was loaded.
- **TAS5805M:** the analog gain is shown in dB (0 to -15.5 dB) instead of a number that grows as
  it gets quieter. The value in the HTTP API is the same as before.
- **TAS5805M:** `/api/dac/settings` and `/api/eq/settings` use the names of the schema
  (`modulation_mode`, `eq_profile_l`/`_r`, `channel_gain_l`/`_r`), so the DAC page shows a
  modulation mode that was changed elsewhere. The old names are still sent.
- **TAS5805M:** after a restart, the DAC page and the HTTP API show the saved mixer mode and EQ
  mode, not the defaults, also before the first playback. The DAC's state when idle has a name,
  "Deep Sleep (Muted)".

## v0.1.0-rc2 (release candidate)

Changes since v0.1.0-rc1.

### Upgrading

- **libFLAC 1.5.0** (was 1.3.3): fixes for malformed frames from a broken or hostile server.
  Patched to decode at most 2 channels and not to insert silence for missing frames, which
  leaves 3.4 KB more heap during playback than 1.3.3 (`components/flac/README.md`).
- **SNTP is on by default** (`CONFIG_SNAPCLIENT_SNTP_ENABLE`): the client sets its clock from
  `pool.ntp.org` (`CONFIG_SNAPCLIENT_SNTP_SERVER`, port `CONFIG_SNAPCLIENT_SNTP_PORT`) or from the
  NTP server the DHCP lease names (`CONFIG_SNAPCLIENT_SNTP_FROM_DHCP`). Only the web UI uses the
  time; playback sync doesn't. Turn it off if the board must not reach the internet.
- Host names looked up over DNS (the SNTP server, a snapserver host given by name) can have at
  most 39 characters, and lwIP caches 2 of them instead of 4: saves ~1.2 KB of RAM.
- The firmware is built with `-Os` (`CONFIG_COMPILER_OPTIMIZATION_SIZE`); the Opus and FLAC
  decoders keep `-O2`. Images are ~5 % smaller and ESP32 builds have 3.5–5.5 KB more free IRAM,
  which becomes audio buffer on boards without PSRAM. Decoding takes the same CPU time as before.
- The `net_functions` component is gone; its mDNS setup is part of `network_interface`.
- Removed components that nothing had used since 2021 and that no longer compiled with IDF 5:
  `protocol`, `rtprx`, `websocket`, `websocket_if` and the top-level `html/` page (websocket on
  port 8088), with their Kconfig options.
- **Improv uses the Improv SDK** (improv-wifi/sdk-cpp) instead of the Improv-WiFi-Library
  submodule. Existing checkouts: `git submodule sync && git submodule update --init`; the old
  `components/improv_wifi/Improv-WiFi-Library` folder can be deleted.
- **UDP logger: switched on in the web UI** (General, NVS key `udp_log`) instead of at build
  time. It is built in by default (+~120 B DRAM, +6.3 KB flash) but starts at boot only when the
  switch is on; off, nothing is allocated.
- lwIP has 12 sockets (was 10, +120 B static DRAM), so the UDP logger fits next to a stereo pair
  with up to 2 followers. The stereo pair allows up to 4 followers by default.
- The TAS5805M EQ's unfinished manual biquad mode is gone (no page ever sent it).
- The IDF components are pinned (`espressif/esp-dsp` 1.8.2, `espressif/mdns` 1.15.1), so every
  checkout builds the same code.

### Boards without PSRAM

- **Minimum-RAM defaults** `sdkconfig.defaults.minram`: turn off what costs RAM and isn't needed
  for Wi-Fi playback of FLAC or PCM (Ethernet, Opus, DSP, UDP logger, SNTP, IPv6). Env
  `adau1961-esp32-minram`. FLAC 44.1 kHz on a WROOM module plays a 950 ms buffer safely with the
  defaults and 1000 ms without Opus or with minram (maximums 1000 / 1050 ms). To keep Ethernet,
  append the Ethernet settings after it (Ethernet now builds with IPv6 off).
  [Boards without PSRAM](doc/hardware.md#boards-without-psram) has the tables.
- `sdkconfig.defaults.minram.esp32s3` for the ESP32-S3 without PSRAM: 43.8 KB more DIRAM; FLAC
  44.1 kHz up to 1075 ms (was 775 ms).
- The *Boards without PSRAM* tables have **safe buffer sizes** (8 of 8 starts right after a
  reset) next to the maximums.
- Improv holds its RAM only while needed: it ends 10 s after Wi-Fi or Ethernet has an IP and no
  Improv command came for 60 s (before: ~9.5 KB for the first 3 minutes after every boot).
- The player task's stack is static and created once; the player no longer aborts when it can't
  get its I2S DMA buffers (the pool is freed instead), and the pool reserve counts DMA-capable
  RAM. Fixes an abort on the ESP32-S3 at its largest buffers.
- Ethernet: the deferred MAC/takeover/static IP work runs in a short-lived task instead of a
  permanent one with 3 KB of stack: +2.7 to +4.1 KB free heap during playback.
- Builds with PSRAM support on a board whose PSRAM is missing or broken
  (`CONFIG_SPIRAM_IGNORE_NOTFOUND`) fall back to internal RAM instead of failing at boot.

### Network

- **Reconnect after 5 s without data** from the server (time replies come every second). A dead
  server host used to leave the client waiting minutes for lwIP to give up.
- Wi-Fi retries the strongest AP after a failed association instead of moving to a weaker one
  of the same network, leaves the AP before a restart (no stale PMF association rejecting the
  first join after the reboot), and logs the driver's join steps.
- Improv fixes: every second command was lost, the network scan came back empty, provisioning
  while connected aborted, "provisioned" was never reported, overflow fixes for long frames,
  SSIDs and passwords; a wrong password now shows "Unable to connect" in web flashers; on boards
  with MCLK on the console RX pin (ADAU1961) Improv now receives (playback waits until Improv has
  ended).
- New component `snapserver_rpc`: client for snapserver's JSON-RPC control port (all requests
  of snapserver 0.31 and its notifications), no heap and no task while idle. The stereo pair
  uses it for its client list.

### Boards

- PCM5102A: output delay 23 frames (measured by luar123, was 20 from the datasheet), so these
  boards no longer play ~67 µs early against the others.
- New option **Use the APLL as I2S clock** (`CONFIG_SNAPCLIENT_I2S_CLK_APLL`), on for the
  ESP32-LyraT 4.3: the MCLK from the default PLL slowed the board's own Wi-Fi at 48 kHz (ping
  50–700 ms, dozens of resyncs; 2 ms with the APLL). It depends on the board layout, so it is off
  elsewhere. Other boards with MCLK on GPIO0 (LyraT 4.2, LyraT-Mini, AI-Thinker ES8388, Muse
  Luxe, Korvo DU1906) with similar symptoms can try it; see *Known issues* in the README.

### Playback and sync

- The DSP (`CONFIG_USE_DSP_PROCESSOR`: EQ, bass boost, bi-amp, software volume) runs in the
  player task as each chunk is about to be played, instead of in the decoder before the server
  buffer: volume and filter changes are heard within ~0.1 s instead of after the buffer (~0.75 s).
  The filters use fixed storage instead of malloc.
- A late player task no longer leaves the output off: when the I2S DMA plays past the written
  audio (the task more than ~23 ms late), the player resyncs. Before, the output could stay
  2–16 ms off without the board noticing, as no underrun was counted (`doc/sync.md`,
  *DMA starvation*).
- The `RESYNCING HARD 2` log line names its cause: `(starved)`, `(empty)` (no chunk queued) or
  `(offset)` (more than the hard resync threshold off).
- If the first I2S DMA callback doesn't come within 500 ms at playback start, the initial sync
  starts over instead of playing from an unknown time.
- The `RESYNCING HARD` lines call the client/server clock offset "server offset" (was
  "latency").

### Web UI

- Works on phones: the navigation bar fits the screen (the tabs scroll sideways), and the
  settings page no longer stays at "Loading settings..." after a reload when the board drops a
  connection (scripts and styles load again, GET requests are retried).
- The status shows the date and time (once SNTP has set the clock) and the BSSID and channel of
  the access point.
- New **Device Info** tab: audio board, DAC and its I2C address, I2C/I2S pins, exact chip and
  revision, flash and PSRAM, MAC, firmware and IDF version, OTA slot and the features compiled
  in. Boards without PSRAM show this too (they have no status page).
- Stereo pair page: the DAC of each device, the search list sorted best match first (same DAC,
  same AP, same group), a sync meter per follower instead of the drift figure, and the Wi-Fi
  signal as a meter. Followers drop single time points more than 150 µs off their fit.
- Fixed: a device name with quotes could run script on the stereo pair page when its Remove
  button was clicked.
- The Wi-Fi TX power is clamped to 8.5–20 dBm, also a value stored by older firmware.

### Diagnostics

- The boot log shows the flash's rated voltage and the VDD_SDIO it gets, `MISMATCH` if they
  don't fit (ESP32 boards with a pull-up on GPIO12 feed a 3.3 V flash 1.8 V and crash randomly;
  see [GPIO12 and the flash voltage](doc/hardware.md#gpio12-and-the-flash-voltage-esp32)). `CONFIG_SNAPCLIENT_FLASH_VDD_FUSE` (off) burns the 3.3 V eFuses
  for such boards.
- HEAPDIAG also reports the reset reason, the last panic (kept across resets), heap integrity,
  DMA-capable RAM and, on PSRAM builds, internal RAM separately.

## v0.1.0-rc1 (release candidate)

Changes since v0.0.4: the RAM work for ESP32 boards without PSRAM (#247–#259) plus sync, network
and test work done on top of it, and the newer `develop` PRs #264–#266.

### Upgrading

- **Built with ESP-IDF 5.5.5** (PlatformIO: espressif32 6.13.0). Older IDF versions are not tested.
- **OTA from v0.0.4:** that firmware still runs the old OTA server on port 8032. Update once with
  `curl snapclient.local:8032 --data-binary @- < snapclient.bin`, afterwards use the web
  interface (**OTA Update** tab) or `POST /api/ota/upload`. The partition table is unchanged.
- An updated image is confirmed only once the board has an IP address (and, with web OTA, the
  upload server runs). An image that doesn't get there within 180 s rolls back to the previous
  one and restarts. Images flashed over serial are not affected.
- Removed menuconfig options: the Wi-Fi "Authentication mode" (the driver negotiates
  WPA/WPA2/WPA3 now) and the APLL sync path (`USE_SAMPLE_INSERTION`; sample insertion is the only
  method).
- The UDP logger is off by default (`CONFIG_ESP32_UDP_LOGGER_ENABLED`).
- mDNS advertises the web UI port, not the old OTA port.

### More audio buffer on boards without PSRAM

The largest server buffer an ESP32-WROOM plays (FLAC 44.1 kHz) went from ~758 ms to ~850 ms
(900 ms without Opus); see the README table under *Boards without PSRAM*.

- PCM chunks come from one fixed pool, set aside when the stream starts (IRAM first, then DRAM down
  to a 32 KB reserve), instead of a malloc per chunk: no heap fragmentation during playback (#258).
  If the buffer doesn't fit, the client stays silent and logs
  `server buffer of ... ms doesn't fit into RAM`.
- One reused wire-chunk buffer per codec (#256); libFLAC's input buffer 8 KB → 1 KB (#257).
- Smaller Wi-Fi and lwIP buffers (#259), task stacks trimmed to measured use (#254, Ethernet,
  mdns), web UI handlers run in httpd with streamed JSON (#252).
- `CONFIG_SNAPCLIENT_DISABLE_OPUS` builds without the Opus decoder: client task 13 KB → 4 KB,
  firmware ~90 KB smaller (#255).
- `CONFIG_SNAPCLIENT_HEAP_DIAG` logs heap and stack use for measurements (#247).

### Sync between boards

- Play time is taken from the I2S DMA callbacks instead of the sample count. The I2S clock runs
  ~5.5 ppm slow at 44.1 kHz; before, boards drifted ~0.33 ms/min apart without noticing.
- The I2S TX FIFO (34 frames on the ESP32) is now counted: all boards played ~0.77 ms late before.
- Playback starts on time: I2S starts on silence, and the first audio frame is placed by the DMA
  callbacks. Start error ~175 µs → within ±15 µs on the ESP32, also with light sleep.
- Codec drivers report their output delay (ADAU1961 25 frames, PCM51xx 20, PCM5102A 23 and ES8388 12
  measured) and the player adds it to the latency; `CONFIG_OUTPUT_DELAY_ADJUST_US` adds a fixed
  amount per board.
- Soft sync: narrower band (48/32 µs instead of 128/64 µs) and a drift term that learns the clock
  rate; board-to-board standard deviation 34–49 µs (was 48–67 µs).
- Time samples are gated by their round trip under Wi-Fi load; time replies are stamped on
  arrival; stale replies are left out while the filter fills; at most 4 time requests in flight.
- The time filter is reset after light sleep (measured by PM callbacks,
  `CONFIG_PM_LIGHT_SLEEP_CALLBACKS`), after idle Wi-Fi power save and after an idle clock drift
  (SPI Ethernet): playback no longer starts milliseconds off with hard resyncs after idle.
- Every codec header (stream change, reconnect) restarts the player with a fresh initial sync, like
  the original client: no more 4–50 ms offset for ~2 s after a stream change.
- Opus and PCM: left channel in the lower half, as for FLAC (channels were swapped).
- New, off by default: **stereo pair** (`CONFIG_SNAPCLIENT_STEREO_PAIR`). Two boards on the same
  access point play in sync over the Wi-Fi TSF timer, so Wi-Fi load on one no longer moves it
  against the other.

### Network

- After a stall, chunks that are already late are skipped before decoding.
- lwIP acknowledges as soon as a full segment has been read (no 250 ms delayed ACK that outlasts
  the server's retransmit timeout under packet loss).
- Wi-Fi joins the strongest AP (all-channel scan), logs every disconnect with its reason.
- Ethernet: `esp_eth_start()` no longer blocks up to 4 s for auto-negotiation; LAN87xx
  auto-negotiation forced at init; static IP kept across the Wi-Fi → Ethernet takeover; fixes for
  the takeover and Wi-Fi fallback.
- The snapserver connection is closed before a restart; a restart request sent before the
  connection was set up is dropped.

### Web UI and OTA

- OTA upload in the web interface and `POST /api/ota/upload` / `GET /api/ota/status`, replacing the
  standalone OTA server (#249).
- Optional HTTP Basic Auth (`CONFIG_HTTP_AUTH_*`), DSP EQ build-time defaults, status page,
  option to build without the web UI (#248).
- Wi-Fi TX power slider (#232), SVG favicon (#251), discovery settings button fixes (#243–#245).

### Boards and codecs

- TAS5825M (#219), MA12070P with 32-bit I2S word mode (#220).
- RaspiAudio Muse Luxe v2 (#265); ES8388 power amplifier off while idle, no more noise while
  sleeping (#266); AI-Thinker A1S headphone detect and key pins fixed (#264).
- ADAU1961: PlatformIO envs with and without PSRAM; volume and mute applied again when the DAC
  starts.
- Exponential volume curve with a configurable dB range (#231).
- The codec starts once the player has set up I2S, and again after a reconnect.
- Fixed: missed sample rate change after a reconnect; Improv keeps the APB clock up while
  provisioning (#246); deleting an unset `snapserver_host` is no longer an error (#260).

### Diagnostics and test tools

- The git version is compiled in and logged at boot.
- `CONFIG_SNAPCLIENT_SYNC_DIAG`: time filter, soft sync, TCP waits and retransmits.
- `test/`: bad Wi-Fi proxy and scripted network tests (`netsim`), board-to-board sync over Line In
  (`sync`), Ethernet stress test (`ethstress`), largest playable buffer (`maxbuf`), build of all
  PlatformIO envs (`buildall`), and a DAC delay test with a marker GPIO
  (`dacdelay`, `CONFIG_SNAPCLIENT_DAC_DELAY_MARKER`, not yet tried by users).

### Known issues

- ESP32-S3: the DMA callback timing jitters by ~90 µs, so an S3 start can be off by that much
  (the soft sync removes it 2.6 s after the start).
- The I2S FIFO lead is measured only for the ESP32 with 16-bit data; ESP32-S2/S3 and 24/32-bit
  output are unchanged.
- See `TODO.md` for open work.
