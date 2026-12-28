# TODO

Open work on this project, roughly in priority order within each section. Pick something, open an
issue or a draft PR to say you are on it, and target `develop`. Only open work is listed here; measurements
and results of finished work are in [doc/ram.md](doc/ram.md), [doc/network.md](doc/network.md)
and [doc/sync.md](doc/sync.md).

## 1. RAM reduction (ESP32 without PSRAM)

Goal: run a plain ESP32 without PSRAM, built with `sdkconfig.defaults`, with a server buffer
(`buf_ms`) of up to ~750 ms. Every KB saved becomes PCM buffer space.

<details>
<summary>Ground rules for this work</summary>

- Reference stream: FLAC, 44.1 kHz, 16 bit, 2 ch. Snapserver uses a fixed FLAC blocksize of 1152
  frames, so one chunk is 4608 B of PCM (~26 ms).
- `buf_ms` is set on the server and unknown at build time: no build-time buffer budget in Kconfig.
- No heap allocation in the audio path at runtime (decode → queue → playback). Variable-size
  allocations fragment the heap.
- PCM chunks may live in IRAM: access those buffers only with aligned 32-bit reads/writes.
- `CONFIG_FREERTOS_USE_TICKLESS_IDLE=y` stays. ESP32 + PSRAM boards are tight on IRAM, so changes to
  `sdkconfig.defaults*` or new IRAM code must build for all ESP32 PlatformIO envs.
- One item per PR. Measure before and after with `CONFIG_SNAPCLIENT_HEAP_DIAG` (free / largest
  block / minimum free heap, stack high-water marks).

</details>

### 1.1 TAS5805M without PSRAM
All TAS5805M boards have PSRAM today. The driver needs ~1 KB static RAM plus a 3 KB fault task; the
blocker is the web UI, which builds large cJSON trees (and 1–64 KB buffers) for the DAC/EQ settings
and schemas. Needs a TAS5805M board to test.

- Measure the JSON size of `/api/dac/settings`, `/api/dac/schema`, `/api/eq/settings` and
  `/api/eq/schema`.
- Serve the schema (static per build) as a file from flash; generate only the current values and
  stream them like the DSP JSON (#252).
- POST: one parameter per request, or a small parser instead of `cJSON_Parse()` on the whole body.
- Fault task (polling) → periodic job without its own stack.

### 1.2 Improv provisioning
- Optional: on boards with MCLK on the console RX pin (ADAU1961), end Improv at the first playback
  start instead of waiting for it (playback ~6 s after boot instead of ~15-18 s), unless a host
  sent a valid Improv frame since boot. Needs a "host seen" flag, a second end path next to the
  stop timer (`wifi_improv_end_now()`, teardown in `improv_deinit_task`) and a deinit variant that
  checks "no host so far" under the lock (race with a first command at playback start). Left out
  for now: a second end path for ~10 s on one board.

### 1.3 ESP32-S3 without PSRAM
`sdkconfig.defaults.minram.esp32s3` plays FLAC 44.1 up to 1075 ms (3 of 3 after a reset). The
README has these maximums but no safe values yet (8 of 8 after a reset, like the ESP32 table).

## 2. Robustness and bugs

### 2.1 Network

- Wi-Fi drops once right after the first got-IP on luar123's boards (#261; an S3 and an ESP32,
  Wi-Fi only, IDF 5.5.6): 0.2–1.3 s after got-IP the station disconnects, lwIP aborts the snapcast
  connection (`netconn err -13`) and the reconnect takes 2.5–5 s. Not seen on the LyraT here. Every
  disconnect is logged with its reason now (6fba946); check the reason in luar123's next log.
- Wi-Fi roaming: the station picks the strongest AP of the network only when it connects. After
  the LyraT's AP was rebooted it moved to another AP at -67 dBm and stayed there after the first
  one (-46 dBm) was back. Options: 802.11k/v (`rm_enabled`, `btm_enabled`) so APs can steer the
  station, or rescan when the RSSI stays low (`esp_wifi_set_rssi_threshold()`,
  `WIFI_EVENT_STA_BSS_RSSI_LOW`) and move to a stronger AP while idle, not during playback.
- Stalls under packet loss (#261), server side. Under loss the server's congestion window shrinks
  to 3–4 segments, so a lost last segment of a chunk waits for the retransmit timeout (min 200 ms,
  doubled to 0.7–1 s if the retransmit is lost too), which empties a 750 ms buffer. Measured on the
  server host (LyraT, netem 2 % loss): `rto_min 50ms` on the LAN route cut stalls ≥ 200 ms from ~30
  to 0–2 per 5 min; `net.ipv4.tcp_thin_linear_timeouts=1` stopped the doubling. Snapserver could
  set `TCP_THIN_LINEAR_TIMEOUTS` / `TCP_RTO_MIN_US` per stream socket. luar123 (#261: Debian,
  kernel 6.12.95) hasn't tried the settings. Next: propose them upstream or document the host
  settings in the README.
- Stream change gives no audio (#111): a client that restarts without closing its TCP connection
  leaves a stale session on snapserver, and `Group.SetStream` sends the codec header to the stale
  one. The client resets its connection before every `esp_restart()` (dda3bdd); reset button,
  crashes and power loss need the server fix, reported as
  [snapcast/snapcast#1575](https://github.com/snapcast/snapcast/issues/1575).
- Dead link detection (no data for 5 s → reconnect): works with a frozen snapserver (`kill -STOP`,
  Wi-Fi, ADAU1961): reconnects 5 s after the last data, retries every ~7 s while the server stays
  frozen, plays ~1 s after it resumes. Also with 60 s of 100 % loss to the board (no ACKs, no
  SYN-ACK): reconnects 5 s after the last data, each connect attempt gives up after ~18 s, plays
  ~1 s after the loss ends. Not tested on Ethernet.
- Wi-Fi associated but no traffic: on 2026-12-21 the AP stopped passing traffic to the ADAU and the
  LyraT at once while both stayed associated (RSSI -51 to -61 dBm). Server connects failed every
  ~19 s (`err -13`); the client never reassociates on its own. Each board recovered only when the
  WPA3 SA query timed out (disconnect reason 209), after 2 and 4 min; the stereo pair follower
  relinked ~14 s later. Seen once, likely caused by the AP. If it recurs, check the AP log first;
  a firmware fix would reassociate after ~2 failed connects, ideally only if the gateway doesn't
  answer either, so a stopped server doesn't churn Wi-Fi.
- IPv4 fallback for IPv6 builds: with `CONFIG_SNAPCLIENT_CONNECT_IPV6` the client skips every
  snapserver whose mDNS answer has no IPv6 address, so it never connects to an IPv4-only server
  (seen on an ADAU1961 board: "didn't find any valid IP in MDNS query" on every lookup). Use IPv4
  if no server has an IPv6 address (TODO in `main/connection_handler.c`). The same loop looks only
  at the first address of each server: check all of them, in IPv4 builds too. Also, only the
  Ethernet code creates an IPv6 link-local address, the Wi-Fi code doesn't. Connecting over IPv6
  is untested.

- Before the web login (#281) goes into `develop`: without a device password, a change sent with a
  body it doesn't need (e.g. `curl -d x=1` to `/post`, `/delete` or `/restart`) gets a 413. `master`
  and `develop` ignore the body, so existing scripts could break. In `web_auth_request()`, read and
  drop a small body (up to 8 KB) when no password is set and `max_len` is 0, also with
  `CONFIG_SNAPCLIENT_WEB_AUTH=n`. Add a case to `test/web_auth`.

### 2.2 Sync and playback

- Hard resyncs: #191, #226 (fixes on develop, waiting for tests).
- Sync between boards (details and numbers in [test/sync/RESULTS.md](test/sync/RESULTS.md)).
  Each board's own error has an sd of ~6–8 µs; between two boards on Wi-Fi the offset wanders
  ±50 µs, and under Wi-Fi load it shifts by 50–200 µs (the stereo pair over the TSF removes both).
  - The LyraT's time round trip is ~5 ms (minimum 1.7 ms) even with arrival stamps, so the delay
    is before the board (Wi-Fi, TCP or server). Needs a packet capture.
  - At 4–6 Mbit/s Wi-Fi load the LyraT often didn't start playing (several restarts per run),
    with every firmware variant. Not investigated.
  - Not tested with the drift term: packet loss, 48 kHz, Opus/PCM chunk sizes, ESP32-S3.
- DAC group delays: each codec driver reports its output delay through `audio_hal`
  (`audio_codec_get_delay`). Known: ADAU1961 25 frames, PCM51xx 20 (datasheet, not measured),
  PCM5102A 23 and ES8388 12 (measured). Still 0 or unconfirmed: take them from the datasheet's
  interpolation filter table or measure them against the ADAU1961 board with a stereo pair and a
  sample rate sweep (offset = A/fS + B):
  - PCM5102A (PCM5100A/5101A): measured by luar123 (#261, `test/dacdelay`, 48 kHz, normal
    filter): 484 µs = 23.2 frames (datasheet 20/fS, 22/fS in the filter section); the driver
    now says 23. Low latency filter (FLT high, 3.5/fS) not measured. PCM51xx (PCM5122 etc.)
    probably has the same filter, still 20 from the datasheet. TAS57xx: probably the same as
    PCM51xx, not confirmed.
  - TAS5805M: depends on the DSP configuration (0–127 samples for the FIR). Measure with the EQ
    flat or off for the driver value, then with one or two presets to see how far the EQ moves
    it (`test/dacdelay/README.md`, amplifier outputs). Needs a free GPIO on the Louder's header.
  - MA120 / MA120X0, MAX98357, PT8211, and the other ESP-ADF boards (LyraTD-MSC, LyraT-Mini, Korvo
    DU1906, Kaluga): no datasheet value. PT8211 has no oversampling filter, so probably ~0.
  - ADAU1961 at 88.2/96 kHz: the driver runs the chip with 96 kHz as its base rate (R17 CONVSR at
    default); the datasheet's 11/fS is for a 48 kHz base. Check that this is in spec and measure.
  - The ADAU1961's 25 frames are from the datasheet: an absolute check needs the I2S data line
    and the analog output on a scope (`click44`).
- DAC delay test for users (2bf0009; luar123 used it for the PCM5102A, see above, with the
  click files posted in #261 instead of the snapserver scripts):
  `CONFIG_SNAPCLIENT_DAC_DELAY_MARKER` pulses a GPIO at the computed I2S time of each `click44`
  click; `test/dacdelay/dacdelay.py` records marker and DAC output on Line In. Next: run it with
  the sound card on the LyraT (expect ~264 µs, the scope value) and the ADAU1961. Preferred for
  users, no extra parts: measure a new DAC relative to a board whose delay is known (`test/sync`
  with `noise44`, one Y cable); needs one reference per DAC family, listed in the README.
- Idle clock with PM: while idle (light sleep) esp_timer runs ~500–2200 ppm off the server, so the
  time filter is reset at playback start. Open: `RTC_CLK_SRC_INT_8MD256` doesn't wake from light
  sleep on one LyraT (likely that board); an accurate idle clock would make the reset unnecessary.
- Absolute play time: the play time counts the 34 frames between `on_sent` and the I2S pin
  (ESP32, 16 bit, 65b5927). Measure ESP32-S3/C3 and 24/32-bit data (scope on the marker GPIO and
  the I2S data line).
- Start latency on the ESP32-S3: on_sent jitters by 4 frames (±90 µs), which moves S3 starts and
  the chunk ages during play by that much. Find a steadier time for the S3 (DMA descriptor
  position, or the I2S TX count).
- Smoother sample insertion: a sync correction drops or repeats one frame (22.7 µs at 44.1 kHz), a
  step in the waveform; in steady state one every 1.5–2 s, more after a start or resync. Measure
  first (loud 5–10 kHz tone, error in windows with a correction vs. the rest). If it shows,
  resample the corrected chunk from N to N∓1 frames with linear interpolation (32-bit access
  only, chunks may be in IRAM).

### 2.3 Boards and codecs

- MCLK and Wi-Fi: `CONFIG_SNAPCLIENT_I2S_CLK_APLL` (on in the LyraT 4.3 defaults) fixed the LyraT's
  Wi-Fi at 48 kHz. On the ADAU1961 board (MCLK on GPIO3) the APLL moved playback ~300 µs later, so
  it stays off there. Open: why the ADAU1961 moves (scope on MCLK and the I2S lines); the other
  boards with MCLK on GPIO0 (LyraT 4.2, LyraT-Mini, AI-Thinker ES8388, Muse Luxe, Korvo DU1906)
  are untested; possibly behind #226 (asked the reporter to try 44.1 kHz and the APLL).
- CPU clock: the LyraT at 240 MHz is ~83 % idle during FLAC playback at both 44.1 and 48 kHz.
  160 MHz is probably enough; check Opus and the DSP before changing the default.
- ADAU1961 with 24-bit streams (rejected for now, see below): for more than 16 bits the player
  sets MCLK to 384 × fs, but the driver always sets R0 INFREQ to 256 × fs, and INFREQ has no
  384 × fs setting. Use MCLK 768 × fs with INFREQ = 10, or the PLL. Test with a 24-bit stream.
- Formats other than 16-bit stereo are rejected for now, for all codecs (error in the log, the
  client stays idle). Supporting mono or 24 bit needs `write_callback`, the Opus copy loop, the PCM
  parser (writes whole 32-bit words for IRAM) and the player to handle them.
- LyraT 4.3 with ESP32 rev v1.0: heap corruption at boot in ~1 of 5 boots shortly after got-IP
  (`udp_sendto()` in the UDP logger, or `heap_caps_free()` in the mDNS lookup), and pings answered
  only after 1–9 s for minutes after most restarts. The rev v3.0 LyraT with the same image is fine.
  Possibly a faulty board: try a second rev v1 board before spending more time on it.

## 3. Features

- Wi-Fi credentials in the web UI (own branch): a network list and SSID/password fields, applied
  like Improv does (old credentials back if the connect fails). Lets an Ethernet board store Wi-Fi
  as a fallback, now that Improv ends once Ethernet has an IP. First move the Wi-Fi scan into the
  `network_interface` component (today in `improv_wifi`, including the wait for a running connect
  attempt), and use it from both Improv and the web UI. Plain HTTP like most routers' setup pages.
- Factory reset with the button (`components/web_auth/reset_button.c`), as an option, off by
  default: 10 s erases the device password as now, 30 s resets everything. It helps when wrong
  network settings make the board unreachable: the reset in the web UI needs the network, and
  Improv only changes the Wi-Fi. Off by default because holding it too long also erases the Wi-Fi
  settings, and then the board needs USB.
- Add missing codecs (Ogg).
- Stereo pair (`stereo_pair` component, `CONFIG_SNAPCLIENT_STEREO_PAIR`; how it works and what it
  measured: [doc/sync.md](doc/sync.md#stereo-pair-over-the-wi-fi-tsf)):
  - Channel assignment: each board should play one channel; today both play the full stream.
  - Without the snapserver a follower can't find its leader after a restart (no playback then
    either).
  - No auth between devices: any device on the LAN can send FOLLOW.
  - Both boards must be on the same AP (Ethernet has no TSF). Fallback when they can't share one
    (several APs, mesh routers): the leader runs a soft AP for the follower and is its TSF source.
    A scratch test showed the follower's TSF follows the leader's AP TSF (+0.02 µs/s) while the
    leader's station link stays up; the ping showed a constant ~1.17 ms offset of unknown origin,
    so check the offset acoustically first. Cost: the follower's audio goes through the leader
    and over the air twice, the leader needs RAM for the AP, and a channel change of the home AP
    drops the follower. Use only when a common AP is not possible.
  - Still to check: the TSF across a beacon loss and a reconnect, longer runs.
- Snapserver JSON-RPC client ([`snapserver_rpc`](components/snapserver_rpc/README.md)): the play/pause/next/previous buttons (#267) on top
  of it; a web page or other users of the notifications.
- Volume buttons for the stream volume (from #208): the buttons (#267) change this client's volume.
  Optional: change the volume of the stream instead (e.g. the MPD player, so for all clients
  playing it), with `Stream.SetProperty` through `snapserver_rpc`. Needs a stream whose control
  script supports volume (e.g. `meta_mpd.py`), and the current volume first, to step from it.
- Bluetooth input (phone → A2DP sink on the board → raw PCM over TCP → snapserver `tcp://`
  source). Original ESP32 only (the only one with Classic Bluetooth; LE Audio needs BT 5.2, which
  none of the chips have). Evaluated on an ADAU1961 board without PSRAM (speaker config: adau1961
  + minram), test code not in the repo, no phone connected during the measurements. FLAC 44.1
  chunks that fit into the pool:
  - No Bluetooth: 39 (~1014 ms).
  - Bluedroid A2DP sink: 9 (~234 ms). Trimmed in menuconfig (1 ACL link, 4 bonds, 20 alarms,
    no BT logs; AVRCP can't be turned off, Bluedroid ties it to A2DP): 10 (~260 ms).
  - BTstack v1.8.3, Classic only: 13 (~338 ms); 10 KB less static DRAM than Bluedroid, image
    1.31 MB instead of 1.58 MB. Its license allows non-commercial use only, which conflicts with
    GPLv3; shipping it needs a commercial license from BlueKitchen.
  - The internal controller costs ~100 KB that no host stack or setting changes: a fixed 56 KB
    DRAM block (`BTDM_RESERVE_DRAM`), ~20 KB IRAM and 3.6 KB DRAM for the closed
    `libbtdm_app.a`, ~7 KB IRAM for coexistence, ~14 KB heap at start. Most of the controller is
    in mask ROM, patched by the library; the existing reverse engineering (BrakTooth sniffer,
    Tarlogic's HCI vendor commands, 39C3 "Liberating Bluetooth on the ESP32") runs on top of the
    stock controller, and there is no open replacement.

  So on boards without PSRAM, Bluetooth and a usable buffer don't fit together (the buffer is set
  on the server for all clients). Options: a PSRAM board (LyraT, Louder Esparagus with Ethernet:
  the best bridge); a board that only bridges and doesn't play; or an external UART HCI
  controller with RTS/CTS (CSR8811, RTL8761 or a second ESP32 with Espressif's controller-only
  firmware) and only the host on the ESP32 (IDF example `bluedroid_host_only_uart`, or BTstack),
  estimated ~30 chunks (~800 ms) with the BTstack host, not measured. Old PR #217 (local A2DP
  playback) predates the RAM rework.

## 4. Cleanup and documentation

- `sdkconfig.defaults.pcm5102a-olimex-esp32-poe` is a full old sdkconfig (~1950 lines) instead
  of a minimal defaults file, so it overrides everything (no PSRAM, no PM) and IDF warns about 16
  unknown symbols from it (read-only `SOC_*` values, options gone in IDF 5.5). Reduce it to the
  board's own settings like the other board files and build all envs.
- Merged firmware file named after the firmware version and chip, e.g.
  `snapclient-v0.1.0-rc1-34-g8373aab-esp32s3.bin`, so a file can be matched to what the device
  reports. `build/project_description.json` has both (`project_version`, `target`); this works
  in a Linux/macOS shell (tested on an S3 build):
  `idf.py merge-bin -o "snapclient-$(python3 -c "import json; d=json.load(open('build/project_description.json')); print(d['project_version'] + '-' + d['target'])").bin"`.
  For Windows too: a CMake target (e.g. `idf.py merged-bin`) that knows `PROJECT_VER` and
  `IDF_TARGET`; check that idf.py runs custom targets. No timestamp: a commit identifies the
  build, and the build time is in the app header.
- Move the snapclient task out of `main/main.c` (~2200 lines: server connection, message
  dispatch, decoders) into its own component.
- Put Kconfig options in better places in the tree.
- Replace the ADF components copied into the tree with files pulled in via `CMakeLists.txt`.
- Component READMEs (what it does, its Kconfig options, how to test it). Missing in:
  `custom_board`, `dsp_processor`, `dsp_processor_settings`, `improv_wifi`, `libbuffer`,
  `libmedian`, `lightsnapcast`, `network_interface`, `opus`, `settings_manager`, `stereo_pair`,
  `tas5805m_settings`, `timefilter`, `ui_http_server`, and the ADF copies `audio_board`,
  `audio_hal`, `audio_sal`, `esp_peripherals` (a short note on what was taken from ADF and what
  was changed).
- Improve documentation in general.
