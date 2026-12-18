# TODO

Open work on this project, roughly in priority order within each section. Pick something, open an
issue or a draft PR to say you are on it, and target `experimental`, which collects the recent
changes until they are merged into `develop` together.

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

### 1.1 Ethernet task stacks
`playback_monitor_task` (3 KB, permanent) and `static_ip_task` (3 KB while configuring) → event
handler or `esp_timer`. `eth_on_playback_stopped()` can block for up to 2.6 s, so it can't simply
run as an `esp_timer` callback.

### 1.2 Minimum-RAM sdkconfig: done
`sdkconfig.defaults.minram` (env `adau1961-esp32-minram`): Ethernet, Opus, DSP, UDP logger, SNTP
and IPv6 off (IPv6 off needed a small fix in `connection_handler.c`; mDNS discovery still works).
Free heap at got IP on the ADAU1961 board, step by step: Ethernet support off +18.4 KB (that run
used Ethernet), Opus off +9.0 KB, SNTP off +0.5 KB, IPv6 off +1.9 KB. Left on, with the numbers in
the file: Improv (+9.5 KB, but only until it ends 3 minutes after boot) and the web UI (+9.6 KB).
maxbuf, chunks of 4608 B that fit (FLAC, 5–10 tries each): 36–39 with Opus, 37–40 without,
37–41 minimum RAM; README table updated (950 / 1000 / 1025 ms at 44.1 kHz). PCM is limited by the
network buffers (~1200 ms in all three). Most of the spread is Improv: in the first 3 minutes
after boot 2 chunks fewer fit (36 instead of 38 with Opus); what Wi-Fi holds adds a chunk or two.
Safe values (README, bold): smallest fit seen right after boot minus 2 chunks, 8 of 8 runs after a
reset each: 900 / 925 / 925 ms FLAC 44.1, 825 / 850 / 850 ms FLAC 48, 1150 ms PCM, 850 ms Opus.
Measured again with the shorter Improv (1.5), 8 of 8 after a reset each (Opus on / off / minimum
RAM): FLAC 44.1 950 / 1000 / 1000 ms, FLAC 48 875 / 925 / 925 ms, PCM 1200 / 1250 / 1250 ms (max
1300 without Opus), Opus 925 ms (max 975). All still play 3 of 3 with the static player task (1.6).
README table updated.

### 1.3 UDP logger on by default?
Pool lowered to 16 lines of 192 B (3.1 KB, was 32 × 256 B = 8.3 KB) and the sender stack to 2560 B;
on PSRAM boards the pool goes to PSRAM. Static cost when enabled: +128–136 B DRAM, +0–12 B IRAM,
+3 KB flash (ESP32, ESP32 + PSRAM, S2, S3). Runtime cost, 750 ms buffer, `flac44`:
- ADAU1961 board (no PSRAM): 13.3 KB less free heap during playback (17.4 KB with the old pool);
  the lowest free heap in the first 10 s of playback drops from 20.7 KB to 7.7 KB (4.1 KB with the
  old pool).
- LyraT (PSRAM): 8.2 KB internal RAM (two task stacks, sockets, queues), pool in PSRAM.

Tested on the ADAU1961 board: device name and mDNS service, all RX commands with bad input and
oversized packets, broadcast off, unicast and back, unicast to an address that never answers, lines
over 192 B (cut, line break kept), 8 parallel web requests (the logger holds 2 of 10 sockets), 400
requests in 5 s (no drops with 16 lines; with a 4-line pool 6 drops, counted, logging recovers), no
resyncs. Broadcast lines sometimes arrive twice (8 of 200; the network, unicast had none). Fixed on
the way: the logger replaced the device's mDNS hostname with `esp32-udp-logger-XXXX` (`<hostname>.local`
stopped resolving), the RX task woke the CPU 5 times a second, a format string bug in
`esp32_udp_logger_set_hostname()`. Stays off by default: too much heap on boards without PSRAM.
Open: on for PSRAM boards only? It broadcasts every log line to the LAN, and anyone on the LAN can
redirect it (`bind`). Not tested: Wi-Fi reconnect, Ethernet.

### 1.4 TAS5805M without PSRAM
All TAS5805M boards have PSRAM today. The driver needs ~1 KB static RAM plus a 3 KB fault task; the
blocker is the web UI, which builds large cJSON trees (and 1–64 KB buffers) for the DAC/EQ settings
and schemas. Needs a TAS5805M board to test.

- Measure the JSON size of `/api/dac/settings`, `/api/dac/schema`, `/api/eq/settings` and
  `/api/eq/schema`.
- Serve the schema (static per build) as a file from flash; generate only the current values and
  stream them like the DSP JSON (#252).
- POST: one parameter per request, or a small parser instead of `cJSON_Parse()` on the whole body.
- Fault task (polling) → periodic job without its own stack.

### 1.5 Improv provisioning only while needed
Done (test client and logs in the scratch notes, LyraT 4.3): Improv ends 10 s after Wi-Fi has an
IP, or 60 s after the last Improv command; without an IP it keeps running (3 min upper bound only
while Ethernet has taken over). It held 9.5 KB for 3 minutes after every boot, now 7.0 KB (task
stack 6 → 4 KB) for ~17 s. Stack measured on every path with HEAP_DIAG logging: scan 2.9 KB (scan
records moved to the heap), connect/wrong credentials 2.8 KB; the USB Serial/JTAG task (8 → 5 KB)
see below. Bugs fixed on the way: every second command was lost (parser kept the checksum
byte), the scan always returned an empty list (IDF 5 `get_ap_num()` after `get_ap_records()`),
provisioning while connected aborted (`set_config()` while the reconnect ran: now reconnects are
held and the old credentials come back if the new ones fail), "provisioned" was never reported
(`isConnected()` returned 0), the device URL kept the first IP, buffer overflows on long frames,
SSID/password lengths, SSIDs of 32 / passwords of 64 bytes (`strcpy`), log lines inside Improv
frames (now waits until a frame is sent). A scan right after boot came back empty until the
station's connect attempt ended; it now waits for it (~6 s).
Then (branch `improv-sdk-cpp`): the protocol part is the Improv SDK (improv-wifi/sdk-cpp v1.2.7, a
submodule in place of the Arduino-only jnthas/Improv-WiFi-Library, of which only `ImprovTypes.h`
was used); `improv_serial.cpp` (plain C API, no class or callback wrapper) keeps the receive buffer,
the serial frames and the commands. Responses
are built without heap (`RpcResponseBuilder`), the scan hands over records instead of a 256 B text
list (SSIDs with commas broke it, networks past 256 B were dropped). Fixed: after an RX overflow
(1 KB of noise) Improv stopped answering, the read waited for bytes the flush had dropped. SDK:
`ssid_end > length` should be `>=` (reads one byte past the data; here the frame checksum).
Also tested on an ESP32-S3 (WT32-SC01 Plus, UART0 console with USB Serial/JTAG as secondary, Improv
over the USB port): same results on every test (scan, info, all error cases, noise, wrong
password / unknown network / provisioning); log lines and Improv frames share the USB port without
broken frames, and the USB log keeps working after the driver is removed. `usb_improv` peak 3.0 KB
of 5 KB (failed connect), `improv_uart` 0.9 KB (no data on UART0); both run, 14.4 KB freed at end.
ADAU1961 board (I2S MCLK on GPIO3 = UART0 RX, a resistor to the USB-UART): Improv got nothing
once MCLK ran, from the codec init at boot on. Now the pin goes back to UART0 after the codec init,
and playback waits until Improv has ended (any board with MCLK on the console RX pin). Tested: all
Improv commands answered, playback starts right after Improv ends (~17 s after boot instead of ~8 s).
An Ethernet IP ends Improv like a Wi-Fi IP (10 s later, 60 s after the last command), even without
Wi-Fi credentials; it used to run for 3 minutes then. ADAU1961 with Ethernet: ends 18 s after boot.
Open:
- Optional: on boards with MCLK on the console RX pin (ADAU1961), end Improv at the first playback
  start instead of waiting for it (playback ~6 s after boot instead of ~15-18 s), unless a host
  sent a valid Improv frame since boot. Needs a "host seen" flag, a second end path next to the
  stop timer (`wifi_improv_end_now()`, teardown in `improv_deinit_task`) and a deinit variant that
  checks "no host so far" under the lock (race with a first command at playback start). Left out
  for now: a second end path for ~10 s on one board.
- Web flasher (web.esphome.io): done. Connect doesn't reset the board; opening the Wi-Fi dialog
  does (on Linux), so Improv is active when the page asks. Chrome's serial reads failed at first
  ("The device has been lost"); after a system package update the web flasher worked. Seen before
  that update, not tried again: installing on the LyraT needed the Boot button (the page's reset
  sequence releases reset too early on Linux), and on the S3's USB Serial/JTAG port the Wi-Fi
  dialog reset the board and failed.

### 1.6 Player start at the largest buffers, ESP32-S3 without PSRAM
Done: the S3 (WT32-SC01 Plus built without PSRAM) aborted at its largest buffers, right after the
pool was retried when Improv ended: the player task (3 KB stack, created at every playback start)
didn't fit, and the retry then hit `ESP_ERROR_CHECK` on the I2S DMA allocation. Now the player task
is static and created once (+3.4 KB `.bss`, same RAM as before but never failing), I2S setup returns
errors, and a player that can't get its DMA buffers frees the pool ("leaves no RAM to start
playback", not seen in the tests). The pool reserve counts DMA-capable RAM: on the S3 the 8 KB RTC
fast RAM is heap too but not DMA-capable, so the 32 KB reserve held up to 8 KB the DMA buffers
couldn't use. The pool now takes RTC fast RAM first (1 FLAC slot, 2 PCM/Opus). S3, v1 build, 3 of
3 after a reset (overnight run before / now, ms): FLAC 44.1 825 / 775, FLAC 48 750 / 700, PCM
1000 / 1000, Opus 775 / 750; 69 runs without a crash. ESP32 (ADAU1961): all README safe values
still play, same pool sizes.
S3 without PSRAM: `sdkconfig.defaults.esp32s3` puts Wi-Fi, heap, FreeRTOS and ringbuf code in
IRAM for PSRAM boards. `sdkconfig.defaults.minram.esp32s3` (IDF appends it after
`sdkconfig.defaults.minram` on the S3) turns that off: 43.8 KB more DIRAM (133.5 → 89.7 KB static).
With minram the S3 plays (3 of 3 after a reset) FLAC 44.1 1075 ms, FLAC 48 1000 ms, PCM 1300 ms,
50–100 ms more than the ESP32 minimum-RAM maximum (1025 / 950 / 1200); no crash in 66 runs. No S3 env
here lacks PSRAM (all Sonocotta S3 boards have it), so it is for custom builds only. README has
the S3 numbers (3 of 3, no safe values yet).

## 2. Robustness and bugs

### 2.1 Network

- Wi-Fi drops once right after the first got-IP on luar123's boards (#261; an S3 and an ESP32,
  Wi-Fi only, IDF 5.5.6): 0.2–1.3 s after got-IP the station disconnects, lwIP aborts the snapcast
  connection (`netconn err -13`) and the reconnect takes 2.5–5 s. Not caused by our code, and not
  seen on the LyraT here. Every disconnect is logged with its reason now (6fba946); check the
  reason in luar123's next log.
- Wrong AP after a restart: in 3 early test restarts the ADAU1961 board joined an AP at −73 dBm
  instead of the one at −51 dBm (same SSID, both channel 6); its time round trip was then 3.3 ms
  instead of 1.5 ms and its playback moved ~300–400 µs. Those joins took 2.5–4.5 s longer, like
  the joins after a reset without leaving the AP: with PMF (WPA3) the AP rejects the first
  association while it checks the old one. Not reproduced in ~100 later restarts (with the APLL
  image, while playing, staggered with a second board, the original test sequence). Changed
  anyway: the station retries the strongest AP twice before it moves on (`failure_retry_cnt`),
  and leaves the AP before `esp_restart()` and waits for the confirmation. The driver's join
  steps are logged at INFO now; check them if it happens again.
- Dead link detection: done. With no data from the server for 5 s (the client sends a time
  request every second, the server answers each) the client drops the connection and connects
  again; before, a dead server host left it waiting until lwIP gave up (minutes). Tested on the
  ADAU1961 board and the LyraT through `netsim_proxy.py`: no reconnect in 60 s of playback, with
  stalls of 3 and 4.5 s, on an idle stream (60 s) or on stream switches; a 12 s stall reconnects
  after 5 s and plays again when the stall ends. The ~3 min outage in the 48 kHz drift run was
  such a silent dead link: both boards stayed associated (beacons kept coming, RSSI steady, no
  Wi-Fi or IP event) while no data passed; the only log line was the player stopping. It ended
  when the AP dropped the stations (SA query timeout, reason 209) and they rejoined within 2 s.
  The timeout would now log it after 5 s and keep reconnecting; whether that also ends such an
  outage earlier depends on whether the AP forwards again before it drops the station. Not
  tested: a real dead link (no ACKs, needs netem), Ethernet.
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
  one. The client now resets its connection before every `esp_restart()` (dda3bdd); reset button,
  crashes and power loss need the server fix, reported as
  [snapcast/snapcast#1575](https://github.com/snapcast/snapcast/issues/1575).

### 2.2 Sync and playback

- Hard resyncs: #191, #226 (fixes on experimental, waiting for tests; close when merged to develop).
- Sync between boards (details and numbers in [test/sync/RESULTS.md](test/sync/RESULTS.md)).
  Current state: correction band 48/32 µs, drift term (`SOFTSYNC_DRIFT_TERM`) on, round trip
  percentile gate (`RTT_PCT_GATE`) on, time filter refill bias fixed. Each board's own error has an
  sd of ~6–8 µs; between two boards on Wi-Fi the offset wanders ±50 µs, and under Wi-Fi load it
  shifts by 50–200 µs (the stereo pair over the TSF removes both). Open:
  - The time filter's drift estimate stays 0 while the crystals drift 3.7–5.8 ppm against the
    server: the offset is only followed, never predicted.
  - The LyraT's time round trip is ~5 ms (minimum 1.7 ms) even with arrival stamps, so the delay
    is before the board (Wi-Fi, TCP or server). Needs a packet capture.
  - At 4–6 Mbit/s Wi-Fi load the LyraT often didn't start playing (several restarts per run),
    with every firmware variant. Not investigated.
  - Not tested with the drift term: packet loss, 48 kHz, Opus/PCM chunk sizes, ESP32-S3.
- DAC group delays: each codec driver reports its output delay through `audio_hal`
  (`audio_codec_get_delay`, ns at the current sample rate; NULL = 0), and the player adds it to the
  client latency. `CONFIG_OUTPUT_DELAY_ADJUST_US` adds a board-specific part (analog stage,
  external amplifier, measured correction). Known: ADAU1961 25 frames, PCM5102A and PCM51xx 20
  (datasheets, not measured), ES8388 12 (measured). Others are 0: take them from the datasheet's
  interpolation filter table or measure them against the ADAU1961 board with a stereo pair and a
  sample rate sweep (below), then return them from the driver:
  - ES8388 (LyraT, AI-Thinker): not in the datasheet. Measured with the LyraT as stereo pair
    follower of the ADAU1961 board (TSF, so no clock error between the boards), LyraT on the
    APLL, noise at 16, 22.05, 32, 44.1 and 48 kHz, offset = A/fS + B fitted: A = 11.5 and 12.3
    frames in two runs (one order reversed), 11.9–12.2 ± 0.4 together, B (fixed part, includes
    the sound card's channel skew) −5 to +26 µs. The driver runs the DAC in single speed mode at
    every rate. Relative to the ADAU1961's 25 frames (datasheet): an absolute check needs the I2S
    data line and the analog output on a scope (`click44`). The same playback start differs by
    10–20 µs from start to start, so one run per rate is not enough for half a frame.
  - Check (ADAU1961 board and LyraT, both with the driver values, LyraT on the APLL, 120 s each):
    LyraT − ADAU1961 offset paired +22 µs at 44.1 kHz (sd 56 µs, right after boot) and +3 µs at
    48 kHz (sd 12 µs), unpaired +47 µs (sd 14 µs); before, with only the ADAU1961 compensated,
    −256 to −260 µs paired. The rest is within the fixed part B above.
  - PCM5102A (PCM5100A/5101A): 20/fS normal filter, 3.5/fS low latency (the filter section says
    22/fS); the driver assumes FLT low (normal filter). Asked luar123 to measure it (#261). PCM5121/5122: 20/fS. TAS57xx: probably
    the same, not confirmed.
  - TAS5805M: depends on the DSP configuration (0–127 samples for the FIR). Measure with the EQ
    flat or off for the driver value, then with one or two presets to see how far the EQ moves
    it (`test/dacdelay/README.md`, amplifier outputs). Needs a free GPIO on the Louder's header.
  - MA120 / MA120X0, MAX98357, PT8211, and the other ESP-ADF boards (LyraTD-MSC, LyraT-Mini, Korvo
    DU1906, Kaluga): no datasheet value. PT8211 has no oversampling filter, so probably ~0.
  - ADAU1961 at 88.2/96 kHz: the driver runs the chip with 96 kHz as its base rate (R17 CONVSR at
    default); the datasheet's 11/fS is for a 48 kHz base. Check that this is in spec and measure.
- Idle clock with PM: while idle (light sleep) esp_timer runs ~500–2200 ppm off the server, on
  Wi-Fi and over SPI Ethernet (W5500); the internal EMAC holds a PM lock and is not affected. The
  time filter is reset at playback start on Wi-Fi with idle power save, or when the learned drift
  is above 50 ppm (0 hard resyncs since). With `PM_LIGHT_SLEEP_CALLBACKS` (IRAM +56–212 B) it is
  reset instead when the chip light-slept > 100 ms since the last start
  (`esp_pm_light_sleep_register_cbs`, ec3dd70); the counter and the 50 ppm check stay only as
  fallback without the option. Details in [test/sync/RESULTS.md](test/sync/RESULTS.md).
  Open: `RTC_CLK_SRC_INT_8MD256` doesn't wake from light sleep on one LyraT (likely that board);
  an accurate idle clock would make the reset unnecessary.
- Absolute play time: `on_sent` fires 34 frames (766 µs at 44.1 kHz) before the frame leaves the
  I2S pin (scope, LyraT), so every board played ~0.77 ms late after the softsync "corrected" a
  −560 µs start error. The play time now counts the 34 frames (ESP32, 16 bit, 65b5927): start age
  +197 to +237 µs, no inserts, ~9 frames dropped at 2.6 s (LyraT, 9 restarts). Open: measure
  ESP32-S3/C3 and 24/32-bit data (scope on the marker GPIO and the I2S data line).
- Start latency: done with zero padding (I2S starts on silence, the first audio frame is placed by
  the DMA callbacks; no gptimer, no IDF private header). Start age on the ADAU −15 to +15 µs with
  and without PM (ISR start was 70–80 µs), see `test/sync/RESULTS.md`. Open: on the ESP32-S3
  on_sent jitters by 4 frames (±90 µs), which moves S3 starts and the chunk ages during play by
  that much. Find a steadier time for the S3 (DMA descriptor position, or the I2S TX count).
- DAC delay test for users (2bf0009, not tried by users yet):
  `CONFIG_SNAPCLIENT_DAC_DELAY_MARKER` pulses a GPIO at the computed I2S time of each `click44`
  click; `test/dacdelay/dacdelay.py` records marker and DAC output on Line In and takes edge →
  click peak (selftest OK; the scope gave 264 µs for the ES8388). Needs a free GPIO and two
  resistors. Next: run it with the sound card on the LyraT (expect ~264 µs) and the ADAU1961.
  Preferred for users, no extra parts: measure a new DAC relative to a board whose delay is known
  (`test/sync` with `noise44`, one Y cable): new delay = known delay + offset. Needs one reference
  per DAC family measured once with the marker or a scope, listed in the README.
- Sync drift fix (play time from the I2S DMA callbacks): no drift in 11 h at 44.1 kHz, and none
  at 48 kHz (ADAU1961 board and LyraT on the APLL, `noise48`, 9.5 h: 0.65 µs/h between the boards,
  offset median 32 µs, sd 32 µs, no hard resyncs).
- Smoother sample insertion: a sync correction drops or repeats one frame (22.7 µs at 44.1 kHz), a
  step in the waveform; in steady state one every 1.5–2 s (0.5–0.65/s measured on the LyraT and
  the ADAU1961 board over Wi-Fi, set by the clock difference to the server), more after a start
  or resync. Measure
  first (loud 5–10 kHz tone, error in windows with a correction vs. the rest). If it shows,
  resample the corrected chunk from N to N∓1 frames with linear interpolation (32-bit access
  only, chunks may be in IRAM).

### 2.3 Boards and codecs

- MCLK and Wi-Fi: on the LyraT 4.3 (MCLK on GPIO0) the jittery MCLK from the default PLL (a
  fractional divider: 13.02 at 48 kHz) slowed its own Wi-Fi at 48 kHz (ping 50–700 ms, dozens
  of resyncs). `CONFIG_SNAPCLIENT_I2S_CLK_APLL` (per board, on in the LyraT 4.3 defaults) takes
  MCLK from the APLL instead: ping 2 ms, no resyncs. On the ADAU1961 board (MCLK on GPIO3) the
  APLL moved playback ~300 µs later (−139/−168 µs against +21…+194 µs, LyraT − ADAU), so it
  stays off there. Open: why the ADAU1961 moves (scope on MCLK and the I2S lines); the other
  boards with MCLK on GPIO0 (LyraT 4.2, LyraT-Mini, AI-Thinker ES8388, Muse Luxe, Korvo DU1906)
  are untested; possibly behind #226 (asked the reporter to try 44.1 kHz and the APLL).
- CPU clock: the LyraT at 240 MHz is ~83 % idle during FLAC playback at both 44.1 and 48 kHz
  (http 8 %, Wi-Fi 4 %, ADF `audio_sys_get_real_time_stats()`). 160 MHz is probably enough;
  check Opus and the DSP before changing the default.
- ADAU1961 with 24-bit streams: for more than 16 bits the player sets MCLK to 384 × fs, but the
  driver always sets R0 INFREQ to 256 × fs, and INFREQ has no 384 × fs setting. Use MCLK 768 × fs
  with INFREQ = 10, or the PLL. Test with a 24-bit stream.
- Formats other than 16-bit stereo: FLAC rejects them (`write_callback` packs 16-bit stereo only),
  PCM/Opus mono plays into stereo I2S slots (twice the speed), 24 bit is untested. PCM drops the
  last 1–3 bytes of a chunk that isn't a multiple of 4 B (the parser writes whole 32-bit words for
  IRAM); pool slots are rounded up to 4 B already. Decide: support mono/24 bit, or reject them
  like FLAC does.
- LyraT 4.3 with ESP32 rev v1.0: heap corruption at boot in ~1 of 5 boots shortly after got-IP
  (`udp_sendto()` in the UDP logger, or `heap_caps_free()` in the mDNS lookup), and pings answered
  only after 1–9 s for minutes after most restarts. The rev v3.0 LyraT with the same image is fine.
  Possibly a faulty board: try a second rev v1 board before spending more time on it.

### 2.4 Dependencies

- libFLAC updated to 1.5.0: done (branch `flac-1.5`). It has the oss-fuzz fixes for malformed
  frames (heap overflow when a frame's predictor order is larger than its blocksize, `2f209573`,
  also `79e462fb`, `1bec35e3`, `0e1535cc`, `c65ef589`). Stock 1.5.0 cost ~2 KB heap and 2.3 KB
  `http` stack (overflowing the 4 KB stack without Opus); two patches in
  `components/flac/CMakeLists.txt` turn that into a saving (see `components/flac/README.md`):
  at most 2 channels (`FLAC__Frame` 3504 → 912 B, the decoder keeps two) and no silence for
  missing frames (a `FLAC__Frame` on the stack, `calloc()` in the audio path). ADAU1961, FLAC
  44.1 kHz, 750 ms: free heap during playback +3.4 KB vs 1.3.3, `http` stack peak unchanged,
  static RAM/IRAM unchanged, flash +5 KB, no resyncs with stalls. PC test with ASan: 3/8-channel
  frames rejected, no silence on a gap, 80,000 corrupted streams without a memory error.

## 3. Features

- Wi-Fi credentials in the web UI (own branch): a network list and SSID/password fields, applied
  like Improv does (old credentials back if the connect fails). Lets an Ethernet board store Wi-Fi
  as a fallback, now that Improv ends once Ethernet has an IP. First move the Wi-Fi scan into the
  `network_interface` component (today in `improv_wifi`, including the wait for a running connect
  attempt), and use it from both Improv and the web UI. Plain HTTP like most routers' setup pages.
- Add missing codecs (Ogg).
- Stereo pairs (one board per channel) over the Wi-Fi TSF. Under Wi-Fi load the time filters of
  two boards drift apart by 100–200 µs, and no filtering of the round trips fixes that (see 2.2).
  The TSF (802.11 timer, kept in step with the AP's beacons by the hardware) is common to all
  stations on one AP and doesn't see the queues:
  - Measured (LyraT and ADAU1961 board, both on Wi-Fi on the same AP, scratch build, not
    committed): once a second esp_timer, `esp_wifi_get_tsf_time()` and the server offset; for
    each server time the TSF difference between the boards. Acoustic offset minus TSF difference:
    −306 µs sd 11.5 µs quiet, −284 µs sd 20.6 µs with 4 Mbit/s UDP load on the LyraT, while the
    acoustic offset itself shifted by 147 µs under load (TSF: 169 µs, correlation +0.88). The
    constant is the codec latency difference. The sd includes each board's own control error
    (~8 µs) and 1 s log timestamps, so it is an upper bound. One quiet and one loaded run only.
  - Reading the TSF takes 100–300 µs (up to 300 ms outliers) and ~380 µs while Wi-Fi power save
    is on; the fastest of 16 reads is steady (47–72 µs during playback). Take a timestamp pair
    the same way (fastest of N, esp_timer before and after).
  - **Implemented** as the `stereo_pair` component (`CONFIG_SNAPCLIENT_STEREO_PAIR`, off by
    default): the follower stores its leader (settings manager). Devices are
    found through the snapserver's client list (JSON-RPC `Server.GetStatus` via `snapserver_rpc`:
    IP, MAC, group; the page warns about another group); everything else is TCP on one
    port per device (queries, FOLLOW, and one link per follower for the time messages, 4/s, and
    the follower's status). The leader's web page (Stereo Pair) adds, removes or takes over
    followers. The follower fits a line through the last 12 points (3 s) and replaces
    `get_diff_to_server()`; without fresh points it falls back to its own filter. Switching
    between the two clocks during playback slews the difference out at 250 µs/s (up to 1.5 ms,
    larger ones switch at once). On another AP than its leader the follower pins its station to
    the leader's BSSID and channel (RAM only, scans only that channel) once idle, since the
    reconnect interrupts playback, and unpins after 30 s if that fails. Stream stopped -> moved
    and linked again: 6 s (2 s until the player is idle, 0.2 s to associate, 1.5 s DHCP, 2 s
    relink); following a leader that changed AP: 8-12 s (the leader's own reconnect ends the
    link for 3-4 s). Costs a 3 KB task (peak 2.4 KB) and 3 sockets (listener, link, one
    short connection; the web server keeps 3 connections instead of 4).
  - Result (ADAU leader, LyraT follower, 100 s quiet / 4 Mbit/s UDP load on the LyraT / quiet):
    acoustic offset median −256/−260/−260 µs, sd 8.6/5.6/5.7 µs; unpaired −254/−270/−233 µs,
    sd 29/16/18 µs. Fit residual 2–4 µs rms. One run each. Leaving and rejoining the pair during
    playback: no step above 61 µs between 0.5 s windows, no hard resync (the clocks were only
    ~20 µs apart; a larger difference is untested).
  - Long test (ADAU leader with 4 followers: LyraT, second LyraT, WT32-SC01 Plus (S3), Louder
    Esparagus on Ethernet; 11 events of 5 min): steady playback sd 5.7-6.6 µs acoustic, also with
    UDP load on the follower or the leader (the leader's clock then moves 150-190 µs against the
    followers' own ones, they move with it); remove/re-add and a takeover during playback without
    a step above 24 µs; the Ethernet board stays on its own clock (no_wifi). After a leader
    restart the pair swings ±100 µs for ~1 min while the leader's own estimate settles; a 3 s fit
    window (12 points instead of 32) narrows that (5..95 % over the second minute 58-96 µs instead
    of 127 µs). Once a leader's time requests took 4 s (after quick OTA and point restarts; not
    reproduced): its clock was seconds off and the followers followed it into hard resyncs. A
    follower now keeps its own clock while the leader's differs from it by more than 2 ms
    (state leader_disagrees); tested with a shifted leader clock: the follower slewed 1 ms back
    in ~4.5 s (250 µs/s, ~11 single frame corrections per second; the player manages up to
    ~870 µs/s) without a hard resync, and a 1 ms jump of the leader's clock while following was
    absorbed in ~2 s. The Louder Esparagus' hard resyncs after idle (light sleep, see "Idle clock
    with PM") also happen without the pair (5 and 22 after 2 min idle; 0 in 3 cycles with the
    pair firmware, whose task then woke 20 times a second; it now wakes once a second while the
    board has no pair). Followers per leader: 2 with the default 10 sockets, up to 4
    with 12 (`CONFIG_LWIP_MAX_SOCKETS`).
  - The TSF is only usable while power save is off: in modem sleep it is corrected at the next
    beacon only (reads off by up to ~100 ms). Points count only after power save has been off
    for 1 s on both boards, i.e. during playback; the follower plays by its own filter for the
    first ~3 s of playback.
  - Open: channel assignment (each board plays one channel) is not part of it; without the
    snapserver a follower can't find its leader after a restart (no playback then either); no
    auth between devices (any device on the LAN can send FOLLOW).
  - Limits: both boards must be associated with the same AP (same BSSID; with several APs a
    roam breaks it until both are on one again, so check the BSSID in every packet). Ethernet has
    no TSF (an Ethernet + Wi-Fi pair needs its own approach, e.g. both on Ethernet). The pair
    syncs the I2S outputs; the analog outputs only match where both codec drivers report their
    output delay (see "DAC group delays"; ADAU1961 and LyraT: +3 to +22 µs, before −258 µs).
  - Fallback when the boards can't share an AP (several APs, mesh routers): the leader runs a
    soft AP for the follower (AP+STA, the AP on the home channel) and is its TSF source.
    Measured with a scratch test app (ADAU1961 board as leader, connected to the home AP at the
    same time; LyraT as follower on its soft AP; UDP ping every 100 ms stamped with the leader's
    `esp_wifi_get_tsf_time(WIFI_IF_AP)` and the follower's STA TSF, 15 min): the follower's TSF
    follows the leader's AP TSF (drift +0.02 µs/s, while the esp_timers drifted −1.8 µs/s), and
    the leader's station link stayed up. The ping shows a constant offset of ~1.17 ms (the same
    after a follower reconnect; not known whether it is the TSF or the ping's own asymmetry) and
    ±55 µs per ping (stamping), so check the offset acoustically before using it. Cost: the
    follower is not on the home network, so its audio goes through the leader (NAPT or a relay)
    and over the air twice; the leader needs RAM for the AP; a channel change of the home AP
    drops the follower. Use only when a common AP is not possible.
  - Still to check: the TSF across a beacon loss and a reconnect, longer runs.
- Snapserver JSON-RPC client: **done** as the `snapserver_rpc` component (control API on the
  server's TCP port, `CONFIG_SNAPSERVER_RPC_PORT`, default 1705). All 16 requests of snapserver
  0.31 plus listening for the 11 notifications. Each call opens a short connection from the
  calling task; responses are streamed through a scanner that reports values by path
  (`server.groups.*.clients.*.host.ip`), so nothing is buffered and nothing is on the heap:
  ~0.8 KB of the caller's stack per call, no task, no socket while idle (the stereo pair task
  still peaks at 2.4 KB of 3.25 KB; its MAC parsing no longer uses sscanf(), 1.1 KB of stack).
  `srpc_self()` finds this client's group and stream, `srpc_self_stream_control()` sends
  play/pause/next/previous to it (for the buttons of #267). The stereo pair uses it for its client list.
  - Flash: ~9.8 KB with every call linked; a build only pays for the calls it uses
    (`--gc-sections`): +144 B in the default build, +2.7 KB net with the stereo pair (its own
    scanner, −1 KB, is gone). Per-call config switches would save ~80 B each, so there are none.
  - Tested against snapserver 0.31 (`test/snapserver_rpc/`): every call on the PC and on the
    ADAU1961 board, including a controllable plugin stream, plus the read-only calls against a
    real installation (9 clients); 16 threads at once against 32 clients; a hostile fake server
    (never answers, drips, floods, hangs up, garbage, 1 MB values, 100000 nested arrays: every
    call ends within the timeout, nothing overflows); fuzzed under ASan/UBSan.
  - A bad server (anyone answering the mDNS query on an untrusted network) can't overflow
    anything or block a call past its timeout, but what it reports is believed. Values are
    cleaned (valid UTF-8, no control characters, safe to log) but not escaped: users must
    escape them for HTML/JSON (`srpc_json_escape()`, used by the stereo pair).
  - Large installations: `Server.GetStatus` costs the board ~7 ms per client, so the default 2 s
    timeout fits ~280 clients (`CONFIG_SNAPSERVER_RPC_TIMEOUT_MS`).
  - Still open: the buttons (#267) on top of it; a web page or other users of the notifications.

## 4. Cleanup and documentation

- Put Kconfig options in better places in the tree.
- Replace the ADF components copied into the tree with files pulled in via `CMakeLists.txt`.
- Fill in missing component descriptions in the README; improve documentation in general.
