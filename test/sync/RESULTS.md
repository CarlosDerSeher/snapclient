# Sync measurements

Results of the sync work (2026-11 to 2026-12, LyraT 4.3 and the ADAU1961 board, IDF 5.5.x, the
firmware on `develop` at that time), moved here from `TODO.md`. They are the baseline to
compare with: repeat a short run (quiet, under Wi-Fi load, stereo pair on and off) after larger
changes rather than trusting these numbers as current. Measured with `sync.py` (offset between two
boards' analog outputs) and the SYNCDIAG log lines unless stated otherwise.

## Sync between boards (time filter and control loop)

- Measured with `sync.py` (LyraT 4.3 vs ADAU1961 board, 200 s each):
  - ~400 µs constant offset from the codecs' output latency (before the codec drivers reported their
    output delay; see "DAC group delays" in `TODO.md`).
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
      −310 µs) with either band: most likely the start estimate (see the time filter refill below),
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
      The Wi-Fi TSF does follow it; see "Stereo pairs" in `TODO.md`.
    - At 4–6 Mbit/s load the LyraT often didn't start playing (several restarts per run), with
      every firmware variant. Cause: after a software restart the MCLK pin (GPIO0) was still a
      clock output and disturbed the board's own Wi-Fi until the next playback. Switched on and
      off within one boot at 4 Mbit/s: ping 61–117 ms and 2.2–2.3 Mbit/s with the clock, 1–3 ms and
      8–11 Mbit/s without. Fixed by `release_mclk_pin()` in main.c: 8 of 8 restarts under 4 Mbit/s
      played after 9 s; before, 1 of 4 never did and the others took 15–33 s.
    - Round trip percentile gate (`RTT_PCT_GATE` in player.c): once the filter is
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
    (35 µs). The refill bias (below) doesn't show; what changes is the wander.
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
  - The time filter's drift estimate stayed 0 in these runs while the crystals drift 3.7–5.8 ppm
    against the server. Wrong as a general statement: the filter does learn the drift
    (`drift_`, used once it is significant) and later runs logged it, 10–16 ppm after stream
    switches (see *Idle clock with power management*).
  - The LyraT's time round trip is ~5 ms (minimum 1.7 ms) even with arrival stamps, so the delay
    is before the board (Wi-Fi, TCP or server). Needs a packet capture.

## Idle clock with power management

- Idle clock with PM: while idle on Wi-Fi (no player PM lock: min 40 MHz plus light sleep),
  esp_timer runs ~1500–2200 ppm off the server with the RC as RTC clock and still ~1150 ppm with
  the ADAU1961 board's 32 kHz crystal; min_freq 80 MHz is worse (~3200–3500 ppm), tickless off
  much worse (~1.8 %). The slow clock moves it but none is accurate: on IDF 5.5.5 the ADAU1961
  board on Wi-Fi drifts −2070 ppm with the RC, −1160 ppm with the crystal and +520 ppm (the other
  way) with 8MD256 (270 s each, spread ±100–200 ppm). So it is mostly how PM/esp_timer accounts
  for the sleep time, not just the oscillator. The reset at playback start
  (ff73502) handles it (0 HARD 2 vs. 4–11 without) and stays needed: IDF 5.5.5 drifts the same
  (LyraT, ~1500–2000 ppm; the 5.5.1 idle reply delay it fixed was the smaller part). It used to
  run only on Wi-Fi with idle power save; over SPI Ethernet (W5500, Louder Esparagus) the chip
  light-sleeps too, without the reset the filter's ~1000 ppm idle drift made playback start ~3 ms
  off with a hard resync every ~2.6 s for a minute (5 and 22 per start). Now it also resets
  when the learned drift is above 50 ppm (logged: −95 to −1028 ppm after 2 min idle): 0 hard
  resyncs in 3 starts each on the Louder and the LyraT. With `PM_LIGHT_SLEEP_CALLBACKS` the
  reset is driven by the light sleep time since the last start (> 100 ms): 2 same-format stream
  switches kept the filter (0 ms slept, drift 10–16 ppm), 2 starts after 120 s idle reset it
  (52–113 s slept, drift −321 to −1292 ppm), 0 hard resyncs on the LyraT, the ADAU1961 board
  (Wi-Fi) and the Louder (W5500). For 180 s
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

## Absolute play time (I2S FIFO lead)

- The player takes the I2S DMA `on_sent` callback as the moment a descriptor's last frame plays.
  It fires when that frame goes into the I2S TX FIFO. Measured on the LyraT with a GPIO pulse at
  the computed play time of a click (`click44`/`click48`) and a copy of the I2S data line on
  another GPIO (scope): the data left the pin 766 µs later at 44.1 kHz and ~700 µs at 48 kHz,
  i.e. 34 frames. The analog click came another 264 µs later (ES8388; the driver says 272 µs).
- Effect: playback starts on the hardware timer about 0.2 ms late (task wake-up), the model then
  sees itself −504 to −602 µs early (22 starts on the LyraT and the ADAU1961 board, constant from
  the first chunk) and the softsync inserts ~22 frames once its 99-chunk median is full (2.6 s).
  After that every board played ~0.77 ms late plus its DAC delay error. Two boards that start
  ~1 s apart (one resets its time filter, one keeps it) are 0.5–0.9 ms apart until both have
  inserted.
- Fix (branch `i2s-fifo-lead`): 34 frames added to the computed play time on ESP32 with 16-bit
  data; the scope then shows the I2S data −12 to +4 µs from the pulse and the analog click 264 µs
  after it. Other targets and 24/32-bit data are not measured (0, unchanged).
- Idle sweep for the light sleep reset (LyraT vs. the ADAU1961 board with PM off as clock
  reference, stereo pair off, 21 starts): idle ≤ 1.4 s mostly slept 0 ms, 1.6–2 s idle 0 or
  392–798 ms, 5 s idle ~2.4 s. Kept filter (0–32 ms slept): −12 to +113 µs in the first 1.5 s;
  reset (392–2509 ms): +61 to +383 µs, both within ±100 µs after 8 s. Without the reset the error
  grows 0.65–2.6 µs per ms slept, so 100 ms is about break-even; no start slept 33–127 ms.

### Start latency (I2S start)

Start age = the first 10 chunk ages after an initial sync (AGELOG test build), ADAU1961 on Wi-Fi,
idle 2 s between starts (5 s with PM), range of the per-start means:

| build | starts | start age |
|---|---|---|
| task enables I2S after the alarm notify | 9 | 171–184 µs |
| alarm ISR sets the TX start bit | 10 | 98–114 µs |
| + alarm target as absolute esp_timer time | 9 | 70–78 µs |
| same, PM on (~2.5 s light sleep before each start) | 9 | 70–80 µs |
| zero padding, offset for the play time (PM off) | 8 | −10 to +15 µs |
| zero padding, PM on | 10 | −15 to +8 µs |
| zero padding, PM on: 48 kHz, Opus, PCM, FLAC | 13 | −14 to +12 µs |

Each start then drops that many frames once the 99-chunk median is full (2.6 s). Zero padding:
I2S starts right away on silence, and silence is written until the first audio frame comes out at
its time (taken from the DMA callbacks, so the task's wake-up doesn't count). The first version
took the time filter's offset at the decision, ~0.7 s before the audio plays: +30 to +40 µs per
start from the clock drift; now it uses the offset extrapolated to the play time. After network
stalls (1.0/2.5/4.0 s, jitter) the late head of the audio is skipped instead (354–882 frames),
start age then −4 to +11 µs.

At the DAC outputs (ADAU1961 restarting vs. a LyraT playing on, `sync.py`, offset in the first
second after a start minus the last second before the stop, 8 starts each, PM off): zero padding
median −2 µs (SD 57), ISR start median 94 µs (SD 151). The two boards wander 20–70 µs SD against
each other in steady play, so single starts can't be judged to better than ~±50 µs.

ESP32-S3 (WT32-SC01 Plus, PM on): on_sent comes at a FIFO level that varies by 4 frames (±90 µs),
so chunk ages jump by ~90 µs and a start can be off by that much (3 of 12 starts at +40 to +90 µs,
with the median of the callbacks during the silence).
