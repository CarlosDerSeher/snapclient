# Sync measurements

Background for the sync code and the stereo pair. Run-by-run numbers are in
[test/sync/RESULTS.md](../test/sync/RESULTS.md); open work is in
[TODO.md](../TODO.md#22-sync-and-playback).

## Current settings
Correction band 48/32 µs, drift term (`SOFTSYNC_DRIFT_TERM`) on, round trip percentile gate
(`RTT_PCT_GATE`) on, time filter refill bias fixed. Each board's own error has an sd of ~6–8 µs;
between two boards on Wi-Fi the offset wanders ±50 µs, and under Wi-Fi load it shifts by
50–200 µs (the stereo pair over the TSF removes both). In steady state a sync correction (one
frame dropped or repeated) happens 0.5–0.65 times a second (LyraT and ADAU1961 board over Wi-Fi,
set by the clock difference to the server).

## Sync corrections without a click
Leaving out or repeating a frame at once makes a step in the waveform, a faint click on high
tones. `frame_shift()` resamples the corrected chunk instead, with an 8 tap filter whose position
moves by one frame from its start to its end.

![A dropped frame, old and new: a jump in one spot, and a shift that grows evenly over the chunk](sync-smoothing.svg)

The picture shows a dropped frame in a chunk of 48 frames, so that it can be seen. A real FLAC chunk
has 1152, so the wave slides 24 times more slowly. Adding a frame works the same way in the other
direction. The bars are the filter weights: at the start and the end of the chunk a frame is copied,
in the middle it lies halfway between two frames and is mixed from the 8 around it.

Measured on Line In with a sine and a forced correction about once a second (drop and add in turn),
75 s per tone, loudest third-octave band more than half an octave away from the tone, dB relative to
the tone:

| | 1 kHz | 5 kHz | 10 kHz |
|---|---|---|---|
| LyraT, step | −44 | −34 | −30 |
| LyraT, spread | −53 | −51 | −49 |
| LyraT, no correction | −53 | −52 | −50 |
| ADAU1961, step | −44 | −34 | −30 |
| ADAU1961, spread | −57 | −55 | −56 |
| ADAU1961, no correction | −57 | −55 | −56 |

So the spread correction is not visible above the noise of the recording. Calculated, it is
−77/−85/−87 dB. The treble gets quieter in the middle of the chunk, by 0.3 dB at 15 kHz and 3 dB
at 18 kHz.

It runs with the DSP on the next chunk, while a whole DMA buffer is queued (~23 ms). For 1152
frames at 240 MHz it takes 0.9 ms on the ADAU1961 board and 1.4 ms on the LyraT (PSRAM, at most
2.5 ms), during playback. Without interruptions: 208,000 cycles (0.87 ms) for a chunk in IRAM,
190,000 in DRAM, and 227,000 in PSRAM on the LyraT.

## CPU load
Busy share of the CPU, from the FreeRTOS run time statistics while playing test tones for about 2 min
each (2026-12-30, 750 ms buffer, Wi-Fi). "One core" is an ESP32 built with `CONFIG_FREERTOS_UNICORE`,
where one core does everything; with two cores the number is for the busier one (core 1).

| Stream | No PSRAM (ADAU1961 board): two cores | one core | one core, 160 MHz | PSRAM (LyraT 4.3): two cores | one core | one core, 160 MHz |
|---|---|---|---|---|---|---|
| FLAC 44.1 kHz | 10 % | 18 % | 22 % | – | 19 % | – |
| PCM 44.1 kHz | – | 35 % | – | – | – | – |
| Opus | 37 % | 46 % | 60 % | 40 % | 53 % | 67 % |
| Opus, bass/treble EQ | 45 % | 54 % | 71 % | – | – | 80 % |

- 240 MHz where nothing else is said. No resync after the start in any of these runs.
- One core at 160 MHz without PSRAM also kept playing Opus with the EQ while the web UI was loaded
  500 times in a row (96 % busy).
- The spread of the chunk ages was ~25 µs at 160 MHz and ~7 µs at 240 MHz (~6 µs at 160 MHz too
  while the web UI kept the CPU busy). Cause not looked into.
- **Opus and PSRAM:** the decoder state (26 KB) is allocated in internal RAM if 32 KB stay free
  there. In PSRAM, where a plain `malloc()` puts it, the `http` task takes 55 % instead of 42 % on
  one core and 43 % instead of 37 % on two. Building for ESP32 rev 3 and up
  (`CONFIG_ESP32_REV_MIN_3`, no PSRAM cache workaround) saves another 6 points; not used, it
  would lock out older chips.
- Not measured: real single-core chips (ESP32-S2, ESP32-C6).

## Sync drift fix
Play time from the I2S DMA callbacks: no drift in 11 h at 44.1 kHz, and none
at 48 kHz (ADAU1961 board and LyraT on the APLL, `noise48`, 9.5 h: 0.65 µs/h between the boards,
offset median 32 µs, sd 32 µs, no hard resyncs).

## DMA starvation
The I2S channel has 2 DMA descriptors of 1023 frames (23.2 ms at 44.1 kHz). After a chunk is
written the DMA holds one full buffer plus the one being filled, so the player task may be late
by up to ~23 ms. If it is later, the DMA plays the buffer that is still being filled, and the
frames written into it afterwards go out one ring later. The driver counts an underrun
(`on_send_q_ovf`) only if the task is still late one descriptor after that, so the play time from
the DMA callbacks kept counting every descriptor as audio: the output stayed 2–16 ms off with an
age of ~0 µs, until the next resync (test build that stalls the player for 5–40 ms every
~10 s, both boards on a stereo pair: 52–56 % of the 0.5 s windows more than 0.5 ms apart, before and
after moving the DSP into the player). The player now checks before each write that
the descriptor playing was written completely (`i2s_starved()`) and resyncs if not: with the same
stalls 0 windows more than 0.5 ms apart (median 4 µs); a resync after a stall restarts within
~21 ms, logged as `RESYNCING HARD 2 (starved)`. Natural stalls of that length were rare
(2 hidden offsets, 1.6 and 17.7 ms, in ~2 h with the DSP in the player, none in ~1.5 h without).

More descriptors don't buy time: `i2s_channel_write()` (IDF 5.5) gives up a half-filled buffer
and takes the next free one as soon as one buffer has finished (`desc_num > 2`: queue spaces
<= 1), so the task may still only be ~23 ms late. With 3 descriptors that skip happens one
buffer before the DMA reaches it, `i2s_starved()` can't see it, and the same stall test left
2–20 ms offsets after stalls of 30–45 ms. Hence 2 descriptors (a static assert keeps it so).

## Absolute play time
`on_sent` fires 34 frames (766 µs at 44.1 kHz) before the frame leaves the
I2S pin (scope, LyraT), so every board played ~0.77 ms late after the softsync "corrected" a
−560 µs start error. The play time now counts the 34 frames (ESP32, 16 bit, 65b5927): start age
+197 to +237 µs, no inserts, ~9 frames dropped at 2.6 s (LyraT, 9 restarts).

## Start latency
Starts with zero padding (I2S starts on silence, the first audio frame is placed by
the DMA callbacks; no gptimer, no IDF private header). Start age on the ADAU −15 to +15 µs with
and without PM (ISR start was 70–80 µs), see `test/sync/RESULTS.md`. On the ESP32-S3
on_sent jitters by 4 frames (±90 µs).

## Idle clock with power management
while idle (light sleep) esp_timer runs ~500–2200 ppm off the server, on
Wi-Fi and over SPI Ethernet (W5500); the internal EMAC holds a PM lock and is not affected. The
time filter is reset at playback start on Wi-Fi with idle power save, or when the learned drift
is above 50 ppm (0 hard resyncs since). With `PM_LIGHT_SLEEP_CALLBACKS` (IRAM +56–212 B) it is
reset instead when the chip light-slept > 100 ms since the last start
(`esp_pm_light_sleep_register_cbs`, ec3dd70); the counter and the 50 ppm check stay only as
fallback without the option. Details in [test/sync/RESULTS.md](../test/sync/RESULTS.md).
`RTC_CLK_SRC_INT_8MD256` doesn't wake from light sleep on one LyraT (likely that board).

## DAC group delays
each codec driver reports its output delay through `audio_hal`
(`audio_codec_get_delay`, ns at the current sample rate; NULL = 0), and the player adds it to the
client latency. `CONFIG_OUTPUT_DELAY_ADJUST_US` adds a board-specific part (analog stage,
external amplifier, measured correction). Known: ADAU1961 25 frames and PCM51xx 20
(datasheets, not measured), PCM5102A 23 and ES8388 12 (measured). Others are 0: take them from the datasheet's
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

## DAC delay test
(2bf0009, not tried by users yet):
`CONFIG_SNAPCLIENT_DAC_DELAY_MARKER` pulses a GPIO at the computed I2S time of each `click44`
click; `test/dacdelay/dacdelay.py` records marker and DAC output on Line In and takes edge →
click peak (selftest OK; the scope gave 264 µs for the ES8388). Needs a free GPIO and two
resistors. Next: run it with the sound card on the LyraT (expect ~264 µs) and the ADAU1961.
Preferred for users, no extra parts: measure a new DAC relative to a board whose delay is known
(`test/sync` with `noise44`, one Y cable): new delay = known delay + offset. Needs one reference
per DAC family measured once with the marker or a scope, listed in the README.

## MCLK and Wi-Fi
on the LyraT 4.3 (MCLK on GPIO0) the jittery MCLK from the default PLL (a
fractional divider: 13.02 at 48 kHz) slowed its own Wi-Fi at 48 kHz (ping 50–700 ms, dozens
of resyncs). `CONFIG_SNAPCLIENT_I2S_CLK_APLL` (per board, on in the LyraT 4.3 defaults) takes
MCLK from the APLL instead: ping 2 ms, no resyncs. On the ADAU1961 board (MCLK on GPIO3) the
APLL moved playback ~300 µs later (−139/−168 µs against +21…+194 µs, LyraT − ADAU), so it
stays off there.

## Stereo pair over the Wi-Fi TSF
Stereo pairs (one board per channel) over the Wi-Fi TSF. Under Wi-Fi load the time filters of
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
- Implemented as the `stereo_pair` component (`CONFIG_SNAPCLIENT_STEREO_PAIR`, off by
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
  board has no pair). Followers per leader: up to 4 with the default 12 sockets
  (`CONFIG_LWIP_MAX_SOCKETS`; 2 with 10).
- The TSF is only usable while power save is off: in modem sleep it is corrected at the next
  beacon only (reads off by up to ~100 ms). Points count only after power save has been off
  for 1 s on both boards, i.e. during playback; the follower plays by its own filter for the
  first ~3 s of playback.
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
- Pair page: each device reports its DAC (`STEREO_PAIR_DAC_LEN`, 12 bytes, part of the protocol;
  older firmware sends none). The page sorts the devices it finds (free, same DAC, same AP, not a
  follower itself, same group) and marks the best match only if it has the same DAC; adding a
  device with another DAC asks first (different DACs may sound different and have another
  delay).
- Sync meter: the page shows the follower's fit error (|fit rms| + |slew|) as a 10-step meter,
  full bar = best (green up to 50 µs "excellent", yellow up to 200 µs "good", red "poor"),
  instead of the drift, which is the slope of a 3 s fit and read up to 150000 ppb from single bad
  points. Wi-Fi signal is shown as the same kind of meter
  (excellent ≥ −55 dBm, good ≥ −67, fair ≥ −75, else weak).
- Outlier rejection: single time points sometimes sat 100–300 µs off the line (one reading of
  291 µs in 3 min, own clock unchanged). A point more than 150 µs off the fit is dropped; 3 in a
  row count as a real change and restart the fit from them. 30 min on the ADAU1961 board pair
  (ADAU leader, ADAU follower): 884 readings, mean 2.9 µs, max 28 µs, none over 50 µs; 9 points
  dropped, all in the first ~10 min after the leader's restart, no restart of the fit.
