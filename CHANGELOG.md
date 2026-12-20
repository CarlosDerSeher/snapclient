# Changelog

## v0.1.0-rc2 (release candidate, not yet released)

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

### Boards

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

### Web UI

- Works on phones: the navigation bar fits the screen (the tabs scroll sideways), and the
  settings page no longer stays at "Loading settings..." after a reload when the board drops a
  connection (scripts and styles load again, GET requests are retried).
- The status shows the date and time (once SNTP has set the clock) and the BSSID and channel of
  the access point.

## v0.1.0-rc1 (release candidate)

Changes since v0.0.4: the RAM work for ESP32 boards without PSRAM (#247–#259) plus sync, network
and test work done on top of it on `experimental`, and the newer `develop` PRs #264–#266.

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
