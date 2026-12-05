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

### 1.2 Minimum-RAM sdkconfig
A defaults file for a plain ESP32 without PSRAM that collects everything that saves RAM: DSP off,
Opus off (`CONFIG_SNAPCLIENT_DISABLE_OPUS`, #255), UDP logger off. Add a PlatformIO env for it and
measure the README "Boards without PSRAM" table with it.

### 1.3 UDP logger on by default?
Its stack cost is fixed (ec187dd: lines go into a fixed buffer pool). It stays off in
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

## 2. Robustness and bugs

### 2.1 Network

- Wi-Fi drops once right after the first got-IP on luar123's boards (#261; an S3 and an ESP32,
  Wi-Fi only, IDF 5.5.6): 0.2–1.3 s after got-IP the station disconnects, lwIP aborts the snapcast
  connection (`netconn err -13`) and the reconnect takes 2.5–5 s. Not caused by our code, and not
  seen on the LyraT here. Every disconnect is logged with its reason now (3b8c89c); check the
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
  one. The client now resets its connection before every `esp_restart()` (0c6aa09); reset button,
  crashes and power loss need the server fix, reported as
  [snapcast/snapcast#1575](https://github.com/snapcast/snapcast/issues/1575).

### 2.2 Sync and playback

- Hard resyncs: #191, #226 (fixes on experimental, waiting for tests; close when merged to develop).
- Switching a playing board from `flac44` to the test server's `idle` stream (a 48 kHz pipe without
  data) gives one HARD 2 at about -51 ms right after the new start, with and without 92f10ee. Find
  out whether it is the format change or the empty stream.
- Sync between boards, measured with `test/sync/` (LyraT 4.3 vs ADAU1961 board, 200 s each):
  - ~400 µs constant offset from the codecs' output latency; see DAC group delays below.
  - The control loop corrects only past ±128 µs median error (`SHORT_OFFSET`, `MINI_OFFSET` 64),
    one frame per chunk. During playback the filter's estimate stays within ±16 µs (sd, max
    ±50 µs per 1 s update) of its trend (LyraT, Wi-Fi), so a narrower band looked possible.
    Measured 48/32 µs against 128/64 µs (LyraT 4.3 and ADAU1961 board, both on Wi-Fi, 120 s per
    run, 3 runs each, `noise44` at volume 100; at 50 % the boards' own output noise was only
    ~10 dB below the signal and half the windows didn't match):
    - Between the boards: sd 34–49 µs vs. 48–67 µs (drift removed), change per 0.5 s 20–24 µs vs.
      24–32 µs. No hard resyncs, no jumps over 200 µs with either.
    - Per board (SYNCDIAG `softsync` line): the playback error (age) averages +30 µs vs. +90 µs
      (the boards drift late, so the loop sits just under its threshold), sd per 10 s 15–24 µs
      vs. 27–37 µs.
    - Corrections: the same rate with both bands, 0.5–0.65 per second (the clock difference to
      the server, ~11–15 ppm), all drops, no inserts and no direction changes. So the narrow band
      doesn't add corrections that undo each other.
    - The median offset between the boards varied by up to 166 µs between runs (−144 to
      −310 µs) with either band: most likely the start estimate (see the refill bias below),
      not the control loop.
    - Not tested: Ethernet, packet loss, 48 kHz.
    - 48/32 µs is now the default. The error still sits just under the band (+30 µs mean): the
      boards drift one way, so a correction only comes once the median reaches the threshold.
  - Drift term (`SOFTSYNC_DRIFT_TERM`, on): a PI controller on the mini median learns the rate and
    spreads single-frame corrections at it; the band stays as the fallback. 45 min per run, LyraT
    on Wi-Fi, ADAU1961 board on Wi-Fi or Ethernet, drift term vs. band only (48/32 µs):
    - Error per board (age): mean −0.2..+0.4 µs vs. +26..+32 µs, sd per 10 s 6–8 µs vs. 19–20 µs,
      |short median| max 28–38 µs vs. 50–59 µs. The band never fired with the drift term.
    - Corrections: 0.31–0.49 frames/s vs. 0.40–0.60, nearly all drops (2–7 inserts per board and
      run); 0–5 direction changes in 46 min. No hard resyncs, no disconnects.
    - Ethernet vs. Wi-Fi made little difference to the board's own error (sd 6 vs. 7 µs with the
      drift term, 19–20 µs band only). A single Wi-Fi delay gave one +1225 µs reading; the medians
      ignored it.
    - Short runs (240 s, both on Wi-Fi) between the boards: sd 23 µs vs. 34–49 µs band only.
    - The board-to-board recording of the long runs failed (the ADAU1961 board was silent: since
      #258 the codec started before the player set up I2S, and without MCLK the ADAU1961 lost
      its DAC enable; fixed, the codec now starts when the player unmutes), so those numbers are
      per board only.
    - Not tested: packet loss, 48 kHz, Opus/PCM chunk sizes, ESP32-S3.
  - Between the boards the offset wanders by ±50 µs over tens of seconds (sd 20–60 µs per 240 s
    run) while each board's own error stays within ±20 µs: it follows the difference of the two
    time filters' offset estimates (correlation +0.88/+0.93). Raw samples with a long round trip
    are biased late and noisy (LyraT on Wi-Fi: +40 µs sd 38 µs at 1.2–1.6 ms, +280 µs sd 340 µs at
    2.2–3 ms, +700 µs sd 1400 µs above 3 ms) and still get ~1/4 of the weight. A gate on the full
    filter (round trip ≤ 1.3 × the lowest of the last 30–60 s) didn't help measurably: sd 20/37/38
    µs vs. 22/35/59 µs without, 3 alternating runs each; dropped. Lower offset process noise
    didn't help in an offline replay either, drift process noise made it much worse. Not audible:
    50 µs is 1.7 cm of listener movement.
  - **Not a solution for stereo pairs** (one board per channel), measured but not committed:
    - The wander comes from the Wi-Fi time samples: with the ADAU1961 board on Ethernet (LyraT on
      Wi-Fi) sd 21/22 µs vs. 22–59 µs with both on Wi-Fi.
    - 4 time requests per second instead of 1 (`NORMAL_SYNC_LATENCY_BUF` 250 ms; the filter
      scales with dt, so its time constant stays) helps on quiet Wi-Fi only: sd 9/9 µs vs.
      22/34 µs, alternating runs. When the LyraT's round trip rose to 3 ms (busy Wi-Fi), both
      drifted the same (48 vs. 42 µs).
    - Under load (UDP to the LyraT, 4 and 6 Mbit/s from the PC) the offset between the boards
      shifts by 100–450 µs from its quiet value (−403 to −436 µs) and changes between runs by
      120–220 µs, while each run stays steady (sd ~14 µs over the last 60 s). Weighting samples
      by their round trip above the window minimum (error × (1 + (excess/1 ms)²)) showed no
      measurable gain, with or without 4/s. Under load the downlink queue is never empty, so even
      the fastest samples carry the one-sided delay, and a round trip can't show how its delay is
      split. Each board of a pair can sit 100–200 µs off on busy Wi-Fi, whatever the filter does.
      The Wi-Fi TSF does follow it; see "Stereo pairs" under 3.
    - At 4–6 Mbit/s load the LyraT often didn't start playing (several restarts per run), with
      every firmware variant. Not investigated.
    - Round trip percentile gate (on `experimental`, `RTT_PCT_GATE` in player.c): once the filter is
      full, a sample counts only if its round trip is below the 5th percentile of the last hour
      plus max(2 × the quiet spread, 200 µs); if nothing passes for 10 s, the fastest sample of
      that time goes in; after 15 min without a pass the floor is learned again. Measured with
      the server on `CLOCK_MONOTONIC_RAW` (600 s quiet, 600 s at 4 Mbit/s UDP to the LyraT, 600 s
      quiet, 2 alternating runs each): the offset between the boards shifts by −89/−93 µs under
      load with the gate vs. −175/−148 µs without, and returns afterwards. Under load the gate
      still lets 35–45 % of the samples through (floor ~1.5 ms, limit ~2.6 ms), so a tighter
      limit might help more (not tested). A second pair of runs gave −53/−38 µs with the gate.
  - The static offset (codec and pipeline latency difference) stays the same from start to start:
    the spread of the board-to-board offset after ADAU1961 reboots (time filter refilled, sd
    63 µs, 6 starts) and after stream restarts with the filter kept (sd 56 µs; Wi-Fi power save
    off, so no reset) is about the same and close to the spread of 40 s windows within one run
    (35 µs). The refill bias below doesn't show; what changes is the wander.
  - The correction rate equals the slope of the time filter's offset estimate plus 5.5 ppm (the
    I2S divider at 44.1 kHz, 14+5/29). That slope changed between and within runs from −18 to
    +16 ppm, the same way on both boards, so it is mostly the server's clock: systemd-timesyncd on
    the test PC slews it (frequency −7.1 ppm, an offset of +7.5 ms being corrected at the time).
    Between boards it cancels; it only matters against clients that follow it differently.
  - Time filter refill (10 ms requests): samples read ~+100 µs (median) higher than the 1 s
    samples after them, at the same round trip, so the estimate at "full" is off by ~150 µs
    (median, max ~350 µs) whatever the count past ~15 samples. Cause: the moment the request
    goes out. With the 10 ms receive timeout the fill requests went out at arbitrary moments;
    the 1 s requests go out right after incoming data. Bursts of 40 requests with the 1 s
    timeout showed no bias, with the 10 ms timeout +67…+137 µs (Wi-Fi only; Ethernet −3 µs).
    Fixed: the receive timeout stays at 1 s (20 starts per board: estimate at "full" +207/+68 µs
    → +73/+9 µs LyraT/ADAU1961, fill ~0.7 s instead of ~0.4 s). Which send moment gives the
    truer offset is unknown; now both phases agree. The LyraT still starts ~35–60 µs higher than
    the ADAU1961; PSRAM (Wi-Fi/lwIP buffers in PSRAM) explains at most ~25 µs of that.
  - The time filter's drift estimate stays 0 while the crystals drift 3.7–5.8 ppm against the
    server: the offset is only followed, never predicted.
  - The LyraT's time round trip is ~5 ms (minimum 1.7 ms) even with arrival stamps, so the delay
    is before the board (Wi-Fi, TCP or server). Needs a packet capture.
- DAC group delays: `CONFIG_DAC_GROUP_DELAY_FRAMES` is 0 for every DAC except the ADAU1961 (25
  frames = 567 µs at 44.1 kHz). Take the others from the datasheet's interpolation filter table or
  measure them with `test/sync/` against the ADAU1961 board (same firmware and DSP settings; swap
  the Line In plugs for a second run to cancel the sound card's skew), then add a `default` per DAC
  in `components/audio_board/Kconfig.projbuild`:
  - ES8388 (LyraT, AI-Thinker): not in the datasheet; first measurement ~336 µs later than the
    ADAU1961, roughly 15 frames (one plug orientation only). With the ADAU1961's 25 frames
    compensated, the LyraT plays ~205 µs (~9 frames) after it at 44.1 kHz. A 48 kHz check (LyraT
    on the APLL, see the GPIO0 item under 2.3; 8 alternating 44.1/48 kHz cycles of 120 s) moved
    the offset by +56 ± 21 µs, where 9 frames predict +16 µs. The fit gives ~30 ± 11 frames plus
    a fixed ~−355 µs, and the 44.1 kHz value itself was −270 to −410 µs that day instead of
    ~−205 µs before. Not conclusive: needs a measurement against an absolute reference (e.g.
    the I2S word clock on a scope or a second sound card channel), not board against board.
  - PCM5102A (PCM5100A/5101A): 20/fS normal filter, 3.5/fS low latency (the filter section says
    22/fS). PCM5121/5122: 20/fS. TAS57xx: probably the same, not confirmed.
  - TAS5805M: depends on the DSP configuration (0–127 samples for the FIR); measure with our
    default EQ.
  - MA120 / MA120X0, MAX98357, PT8211, and the other ESP-ADF boards (LyraTD-MSC, LyraT-Mini, Korvo
    DU1906, Kaluga): no datasheet value. PT8211 has no oversampling filter, so probably ~0.
  - ADAU1961 at 88.2/96 kHz: the driver runs the chip with 96 kHz as its base rate (R17 CONVSR at
    default); the datasheet's 11/fS is for a 48 kHz base. Check that this is in spec and measure.
- Idle clock with PM: while idle on Wi-Fi (no player PM lock: min 40 MHz plus light sleep),
  esp_timer runs ~1500–2200 ppm off the server with the RC as RTC clock and still ~1150 ppm with
  the ADAU1961 board's 32 kHz crystal; min_freq 80 MHz is worse (~3200–3500 ppm), tickless off
  much worse (~1.8 %). The slow clock moves it but none is accurate: on IDF 5.5.5 the ADAU1961
  board on Wi-Fi drifts −2070 ppm with the RC, −1160 ppm with the crystal and +520 ppm (the other
  way) with 8MD256 (270 s each, spread ±100–200 ppm). So it is mostly how PM/esp_timer accounts
  for the sleep time, not just the oscillator. The reset at playback start
  (cc7fa7c) handles it (0 HARD 2 vs. 4–11 without) and stays needed: IDF 5.5.5 drifts the same
  (LyraT, ~1500–2000 ppm; the 5.5.1 idle reply delay it fixed was the smaller part). It used to
  run only on Wi-Fi with idle power save; over SPI Ethernet (W5500, Louder Esparagus) the chip
  light-sleeps too, without the reset the filter's ~1000 ppm idle drift made playback start ~3 ms
  off with a hard resync every ~2.6 s for a minute (5 and 22 per start). Now it also resets
  when the learned drift is above 50 ppm (logged: −95 to −1028 ppm after 2 min idle): 0 hard
  resyncs in 3 starts each on the Louder and the LyraT. For 180 s
  after boot Improv's PM lock blocks light sleep, so the clock stays accurate there.
  `RTC_CLK_SRC_INT_8MD256` boot-looped the LyraT on IDF 5.5.1 (RTC watchdog reset ~6 s after
  Wi-Fi connect): 5.5.1 lost the flag that keeps the 8 MHz oscillator on in sleep after a
  software reset, fixed in 5.5.2 (`752e4e89`). On 5.5.5 the flag is set, but the chip still
  sometimes doesn't wake from light sleep: without Wi-Fi, a loop of `esp_light_sleep_start()`
  with timer wakeup ends in `RTCWDT_RTC_RESET` within 20–50 sleeps (10–80 ms each); with the RC
  clock 500 sleeps pass. In the firmware it shows ~2 s after Improv's PM lock is released as a
  hang, a system reset or an IllegalInstruction panic from one flipped bit in IRAM. The slow
  clock calibration is fine (2000 × 10 cycles: no zeros, ±0.07 %). Only this LyraT fails: the
  ADAU1961 board (same ESP32-D0WD-V3 rev v3.0, identical sleep/flash/clock options) and the
  Louder-Esparagus (rev v3.1, PSRAM) pass 500 sleeps with 8MD256, and the LyraT also fails with
  PSRAM turned off. Likely a weak 8 MHz oscillator or supply on that one board, so not reported to
  esp-idf; 8MD256 can't be used for the drift test on the LyraT.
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
  (MCLK on GPIO3) is not affected. Possibly behind #226 and #117 (asked the reporters to test
  44.1 kHz and the APLL as I2S clock, with sample insertion on). No matching esp-idf issue found.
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
  - Sketch: a pair is configured in the web UI (role leader/follower, the other board's address
    or a pair name for a broadcast, UDP port). The leader sends its mapping a few times a second
    over UDP: (TSF, esp_timer, server time estimate) with the TSF read as above. The follower
    reads its own TSF the same way and plays at the leader's server time instead of its own
    estimate: server time = leader's server time at the same TSF, so the packet's delay doesn't
    matter. Falls back to its own time filter when packets stop, the TSF jumps or the BSSIDs
    differ.
  - Limits: both boards must be associated with the same AP (same BSSID; with several APs a
    roam breaks it until both are on one again, so check the BSSID in every packet). Ethernet has
    no TSF (an Ethernet + Wi-Fi pair needs its own approach, e.g. both on Ethernet). The codec
    latency difference still needs the per-DAC group delay or a trim (see "DAC group delays").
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
  - Before building it: repeat the measurement with more runs and both boards on the same
    firmware, and check the TSF across a beacon loss and a reconnect.

## 4. Cleanup and documentation

- Wi-Fi TX power (#232) follow-ups: the boot-time TX power block appears twice in `wifi_start()`;
  fold it into one helper, clamp the stored value at boot (only the web handler clamps to 34–80)
  and log errors from `esp_wifi_set_max_tx_power()`.
- Compiler warnings in our code: unused `audioCodecCanSleep`, `uxHighWaterMark` and `MIN` in
  `player.c`, `mac_address` in `wifi_interface.c`, `waitStart` in `connection_handler.c`; the
  deprecated `smi_mdc_gpio_num` / `smi_mdio_gpio_num` in `eth_interface.c` (use `smi_gpio`).
- Remove unused `tas5805m_settings_get_json()` and `tas5805m_settings_get_schema_json()`.
- Release tags: tag test builds on `experimental` (e.g. `v0.0.5-exp.1`) so the `git describe`
  version in testers' logs is readable.
- Put Kconfig options in better places in the tree.
- Replace the ADF components copied into the tree with files pulled in via `CMakeLists.txt`.
- Fill in missing component descriptions in the README; improve documentation in general.
