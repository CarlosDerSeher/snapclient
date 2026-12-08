# TODO

Open work on this project, roughly in priority order within each section. Pick something, open an
issue or a draft PR to say you are on it, and target `experimental`, which collects the recent
changes until they are merged into `develop` together.

This copy on `develop` mirrors the list on `experimental`. Work described there as done or
implemented (commit hashes, `test/`, stereo pair, sync and RAM changes) is on `experimental` and
reaches `develop` with that merge.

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

### 1.2 Minimum-RAM sdkconfig
A defaults file for a plain ESP32 without PSRAM that collects everything that saves RAM: DSP off,
Opus off (`CONFIG_SNAPCLIENT_DISABLE_OPUS`, #255), UDP logger off. Add a PlatformIO env for it and
measure the README "Boards without PSRAM" table with it.

### 1.3 UDP logger on by default?
Its stack cost is fixed (3f2dd91: lines go into a fixed buffer pool). It stays off in
`sdkconfig.defaults` because the pool costs 32 × 256 B ≈ 8 KB plus two tasks. Lower the pool (e.g.
16 × 192 B ≈ 3 KB), then decide whether to turn it back on; build-check all envs.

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

### 1.5 Optimize for size (`-Os`)
The defaults build with `-O2` (`CONFIG_COMPILER_OPTIMIZATION_PERF`). `-Os` measured on the
ADAU1961 board and the LyraT: image −6 %, flash code −8/−9 %, IRAM −4.3/−5.3 KB (more PCM buffer
on boards without PSRAM), DRAM about the same. CPU of the receive/decode task: FLAC unchanged
(13–17 % of a core), Opus 34 → 45 % and 42 → 47 %. Sync over Line In inconclusive (one run each;
the two boards wander 20–70 µs between runs anyway). Next: `-Os` with the Opus and FLAC components
at `-O2`, more alternating sync runs, then build-check all envs.

## 2. Robustness and bugs

### 2.1 Network

- Wi-Fi drops once right after the first got-IP on luar123's boards (#261; an S3 and an ESP32,
  Wi-Fi only, IDF 5.5.6): 0.2–1.3 s after got-IP the station disconnects, lwIP aborts the snapcast
  connection (`netconn err -13`) and the reconnect takes 2.5–5 s. Not caused by our code, and not
  seen on the LyraT here. Every disconnect is logged with its reason now (6fba946); check the
  reason in luar123's next log.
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
  set `TCP_THIN_LINEAR_TIMEOUTS` / `TCP_RTO_MIN_US` per stream socket. Waiting for luar123's
  answer in #261, then propose upstream or document the host settings in the README.
- Stream change gives no audio (#111): a client that restarts without closing its TCP connection
  leaves a stale session on snapserver, and `Group.SetStream` sends the codec header to the stale
  one. The client now resets its connection before every `esp_restart()` (dda3bdd); reset button,
  crashes and power loss need the server fix, reported as
  [snapcast/snapcast#1575](https://github.com/snapcast/snapcast/issues/1575).

### 2.2 Sync and playback

- Hard resyncs: #191, #226 (fixes on experimental, waiting for tests; close when merged to develop).
- Sync between boards (details and numbers in [test/sync/RESULTS.md](https://github.com/CarlosDerSeher/snapclient/blob/experimental/test/sync/RESULTS.md)).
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
    22/fS); the driver assumes FLT low (normal filter). PCM5121/5122: 20/fS. TAS57xx: probably
    the same, not confirmed.
  - TAS5805M: depends on the DSP configuration (0–127 samples for the FIR); measure with our
    default EQ.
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
  fallback without the option. Details in [test/sync/RESULTS.md](https://github.com/CarlosDerSeher/snapclient/blob/experimental/test/sync/RESULTS.md).
  Open: `RTC_CLK_SRC_INT_8MD256` doesn't wake from light sleep on one LyraT (likely that board);
  an accurate idle clock would make the reset unnecessary.
- Absolute play time: `on_sent` fires 34 frames (766 µs at 44.1 kHz) before the frame leaves the
  I2S pin (scope, LyraT), so every board played ~0.77 ms late after the softsync "corrected" a
  −560 µs start error. The play time now counts the 34 frames (ESP32, 16 bit, 65b5927): start age
  +197 to +237 µs, no inserts, ~9 frames dropped at 2.6 s (LyraT, 9 restarts). Open: measure
  ESP32-S3/C3 and 24/32-bit data (scope on the marker GPIO and the I2S data line).
- Start latency: done with zero padding (I2S starts on silence, the first audio frame is placed by
  the DMA callbacks; no gptimer, no IDF private header). Start age on the ADAU −15 to +15 µs with
  and without PM (ISR start was 70–80 µs), see [test/sync/RESULTS.md](https://github.com/CarlosDerSeher/snapclient/blob/experimental/test/sync/RESULTS.md). Open: on the ESP32-S3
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
- Sync drift fix (play time from the I2S DMA callbacks): no drift in 11 h at 44.1 kHz. Check 48 kHz.
- Smoother sample insertion: a sync correction drops or repeats one frame (22.7 µs at 44.1 kHz), a
  step in the waveform; in steady state one every 1.5–2 s (0.5–0.65/s measured on the LyraT and
  the ADAU1961 board over Wi-Fi, set by the clock difference to the server), more after a start
  or resync. Measure
  first (loud 5–10 kHz tone, error in windows with a correction vs. the rest). If it shows,
  resample the corrected chunk from N to N∓1 frames with linear interpolation (32-bit access
  only, chunks may be in IRAM).

### 2.3 Boards and codecs

- MCLK on GPIO0 slows the board's own Wi-Fi at 48 kHz (LyraT 4.2/4.3 and the AI-Thinker
  ES8388 board configs put MCLK on GPIO0; the ESP32 can only output MCLK on GPIO0, 1 or 3).
  The I2S clock comes from PLL_F160M through a fractional divider (256 × fs: 14+5/29 at
  44.1 kHz, 13.02 at 48 kHz), independent of the CPU clock. LyraT at 48 kHz: ping median/p95
  8.0/27 ms vs. 1.7/4.1 ms at 44.1 kHz, time sync round trip ~13–16 ms vs. 1.5–1.7 ms, so the
  time filter gets noisy and the board resyncs repeatedly. With `I2S_CLK_SRC_APLL` in
  `player_setup_i2s()` it is gone (ping 1.7/4.0 ms, round trip 1.5 ms). The ADAU1961 board
  (MCLK on GPIO3) is not affected. Possibly behind #226 (asked the reporter to test 44.1 kHz
  and the APLL as I2S clock, with sample insertion on; #117, the same symptom, is closed). No matching esp-idf issue found.
  Fix: a Kconfig option "Use APLL for I2S", only where `SOC_I2S_SUPPORTS_APLL` (ESP32,
  ESP32-S2), default on for the boards with MCLK on GPIO0. Only as the clock source; the old
  APLL tuning sync is not stable. The APLL's own rate error replaces the divider's 5.5 ppm at
  44.1 kHz: check the correction rate and the sync drift fix (2.2) with it.
- CPU clock: the LyraT at 240 MHz is ~83 % idle during FLAC playback at both 44.1 and 48 kHz
  (http 8 %, Wi-Fi 4 %, ADF `audio_sys_get_real_time_stats()`). 160 MHz is probably enough;
  check Opus and the DSP before changing the default.
- ADAU1961 with 24-bit streams: for more than 16 bits the player sets MCLK to 384 × fs, but the
  driver always sets R0 INFREQ to 256 × fs, and INFREQ has no 384 × fs setting. Use MCLK 768 × fs
  with INFREQ = 10, or the PLL. Test with a 24-bit stream.
- LyraT 4.3 with ESP32 rev v1.0: heap corruption at boot in ~1 of 5 boots shortly after got-IP
  (`udp_sendto()` in the UDP logger, or `heap_caps_free()` in the mDNS lookup), and pings answered
  only after 1–9 s for minutes after most restarts. The rev v3.0 LyraT with the same image is fine.
  Possibly a faulty board: try a second rev v1 board before spending more time on it.

### 2.4 Dependencies

- Update libFLAC: the submodule is at 1.3.3+85 (has the 1.3.4 CVE fix), upstream at 1.5.0 with
  oss-fuzz fixes for malformed frames; most important a heap overflow when a frame's predictor
  order is larger than its blocksize (`2f209573`), also `79e462fb`, `1bec35e3`, `0e1535cc`,
  `c65ef589`. Matters only with a broken or hostile server, but mDNS discovery accepts any server
  on the LAN.
  <details>
  <summary>RAM trade-off (measured with 1.5.0 on an ESP32 without PSRAM)</summary>

  - About 2 KB more decoder heap (45.2 vs 43.1 KB).
  - `read_frame_()` keeps a 3.5 KB `FLAC__Frame` on the stack to insert silence for missing frames
    (new in 1.4.0, no switch to turn it off). The `http` task then peaks at 4.8 KB with FLAC
    instead of 2.5 KB, which overflows the 4 KB stack used without Opus (#255).
  - Options: raise the `http` stack to 6 KB (+2 KB RAM), patch the padding out of
    `stream_decoder.c`, or stay on 1.3.3 and backport only the small checks. Patch a copy in the
    build directory from `components/flac/CMakeLists.txt`, not the submodule.
  - 1.5.0 also needs `metadata_iterators.c` excluded (it calls `lstat()`, which newlib lacks).

  </details>

## 3. Features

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
    found through the snapserver's client list (JSON-RPC `Server.GetStatus` on its TCP control
    port: IP, MAC, group; the page warns about another group); everything else is TCP on one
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

## 4. Cleanup and documentation

- Wi-Fi TX power (#232) follow-ups: the boot-time TX power block appears twice in `wifi_start()`;
  fold it into one helper, clamp the stored value at boot (only the web handler clamps to 34–80)
  and log errors from `esp_wifi_set_max_tx_power()`.
- Compiler warnings in our code: unused `audioCodecCanSleep`, `uxHighWaterMark` and `MIN` in
  `player.c`, `mac_address` in `wifi_interface.c`; the
  deprecated `smi_mdc_gpio_num` / `smi_mdio_gpio_num` in `eth_interface.c` (use `smi_gpio`).
- Remove unused `tas5805m_settings_get_json()` and `tas5805m_settings_get_schema_json()`.
- Put Kconfig options in better places in the tree.
- Replace the ADF components copied into the tree with files pulled in via `CMakeLists.txt`.
- Fill in missing component descriptions in the README; improve documentation in general.
