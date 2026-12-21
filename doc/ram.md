# RAM measurements (ESP32 without PSRAM)

How the RAM limits in [Boards without PSRAM](hardware.md#boards-without-psram) were found, and what the RAM-saving changes measured. Open work is in
[TODO.md](../TODO.md#1-ram-reduction-esp32-without-psram).

## Minimum-RAM sdkconfig
`sdkconfig.defaults.minram` (env `adau1961-esp32-minram`): Ethernet, Opus, DSP, SNTP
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
Measured again with the shorter Improv ([below](#improv-provisioning-only-while-needed)), 8 of 8 after a reset each (Opus on / off / minimum
RAM): FLAC 44.1 950 / 1000 / 1000 ms, FLAC 48 875 / 925 / 925 ms, PCM 1200 / 1250 / 1250 ms (max
1300 without Opus), Opus 925 ms (max 975). All still play 3 of 3 with the static player task ([below](#player-start-at-the-largest-buffers-esp32-s3-without-psram)).
README table updated.

## UDP logger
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
`esp32_udp_logger_set_hostname()`. Too much heap to run by default on boards without PSRAM, so it
is built in but started only when switched on in the web UI (General, read at boot, NVS key
`udp_log`). Switched off, nothing is allocated and the log hook isn't installed. With the default 12
lwIP sockets it fits next to a stereo pair with up to 2 followers (`CONFIG_LWIP_MAX_SOCKETS` went
from 10 to 12 for it, +120 B static DRAM). Not tested: Wi-Fi reconnect,
Ethernet.

Starting and stopping it without a restart would need fixes in the fork first:
`esp32_udp_logger_stop()` deletes tasks that may be blocked in lwIP, leaves the IP event handler
registered (the next IP event starts it again) and never frees the pool and queues, and
`esp32_udp_logger_autostart()` runs only once. A live start during playback would take its ~13 KB
from the 32 KB DRAM reserve.

## Improv provisioning only while needed
LyraT 4.3: Improv ends 10 s after Wi-Fi has an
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

Then (#270): the protocol part is the Improv SDK (improv-wifi/sdk-cpp v1.2.7, a submodule in
place of the Arduino-only jnthas/Improv-WiFi-Library, of which only `ImprovTypes.h` was used);
`improv_serial.cpp` (plain C API, no class or callback wrapper) keeps the receive buffer, the
serial frames and the commands. Responses are built without heap (`RpcResponseBuilder`), the scan
hands over records instead of a 256 B text list (SSIDs with commas broke it, networks past 256 B
were dropped). Fixed: after an RX overflow (1 KB of noise) Improv stopped answering, the read
waited for bytes the flush had dropped. SDK: `ssid_end > length` should be `>=` (reads one byte
past the data; here the frame checksum).
Also tested on an ESP32-S3 (WT32-SC01 Plus, UART0 console with USB Serial/JTAG as secondary,
Improv over the USB port): same results on every test (scan, info, all error cases, noise, wrong
password / unknown network / provisioning); log lines and Improv frames share the USB port without
broken frames, and the USB log keeps working after the driver is removed. `usb_improv` peak 3.0 KB
of 5 KB (failed connect), `improv_uart` 0.9 KB (no data on UART0); both run, 14.4 KB freed at end.
ADAU1961 board (I2S MCLK on GPIO3 = UART0 RX, a resistor to the USB-UART): Improv got nothing
once MCLK ran, from the codec init at boot on. Now the pin goes back to UART0 after the codec
init, and playback waits until Improv has ended (any board with MCLK on the console RX pin).
Tested: all Improv commands answered, playback starts right after Improv ends (~17 s after boot
instead of ~8 s). An Ethernet IP ends Improv like a Wi-Fi IP (10 s later, 60 s after the last
command), even without Wi-Fi credentials; it used to run for 3 minutes then. ADAU1961 with
Ethernet: ends 18 s after boot.

Web flasher (web.esphome.io): Connect doesn't reset the board; opening the Wi-Fi dialog
does (on Linux), so Improv is active when the page asks. Chrome's serial reads failed at first
("The device has been lost"); after a system package update the web flasher worked. Seen only
before that update and not tried again: installing on the LyraT needed the Boot button (the
page's reset sequence released reset too early on Linux), and on the S3's USB Serial/JTAG port
the Wi-Fi dialog reset the board and failed.

## Ethernet: no permanent task for deferred work
Ethernet work that has to wait for playback to stop (MAC unification, takeover, a static IP that
came up during playback) was done by `eth_playback_mon`, a permanent 3 KB task. Now a one-shot
`esp_timer` starts when playback stops; after the 2 s grace period (playback may restart, e.g. on
RESYNCING HARD), if something is pending, a short-lived task `eth_deferred` (3 KB, peak 1.9 KB)
does the work and deletes itself. It can block for ~2.6 s, too long for the `esp_timer` task. The
timer callback doesn't log: `esp_timer` has a 2 KB stack with ~0.7 KB free at its peak. If the
task can't be created (no RAM), the timer retries every 2 s until it can, playback starts or
nothing is pending any more; HEAPDIAG then logs `eth deferred task: N creates failed`. It needs
~3.4 KB, and the pool leaves 32 KB of DRAM free, so it can only fail while something else
(web/OTA session) holds that reserve, which ends on its own. Tested with 3 faked failures: the
fourth attempt did the takeover.
`eth_static_ip` (3 KB) stays a task: it lives ~1-3 s at link-up in static mode, never during
playback (deferred then).

Measured with `test/ethstress` (DHCP and static, cable out/in during playback, OTA), ADAU1961
(LAN8720, minram with Ethernet added and IPv6 on, 700 ms) and Louder Esparagus (W5500, PSRAM, no cable
steps), before and after: 0 crashes, 0 timeouts. Free heap during playback on the ADAU1961, median
per boot: 68.0 → 71.6 KB, +2.7 to +4.1 KB; Esparagus +2.6 to +4.2 KB. Static DRAM +8 B, IRAM
unchanged.

Ethernet with `sdkconfig.defaults.minram` (Ethernet settings appended after it) didn't build:
minram turns IPv6 off, and `eth_interface.c` used the IPv6 netif calls and the dual-stack
`ip_addr_t` fields (gateway ping) unconditionally. No env combines the two, so it went unnoticed.
Fixed (IPv6 parts under `CONFIG_LWIP_IPV6`); measured on the ADAU1961 with `test/ethstress`
(0 crashes, 0 timeouts, gateway ping in the static IP step works), IPv6 off against on: free heap
during playback +2.2 to +3.5 KB (median per boot), static DRAM −1.6 KB, image −29 KB.

## TAS5805M: no task waiting for the first playback
The TAS5805M settings that need the I2S clocks (EQ, mixer mode, channel gains) were restored by
`tas5805m_poll_play`, a 4 KB task started at boot that checked every 200 ms whether the amp was in
PLAY. The check read the driver's cached state, so it only waited for the first codec start; on
an idle board the task never ended (4 KB held, 5 wakeups per second). Now main calls
`tas5805m_settings_codec_started()` right after each codec start, which happens only once I2S
runs (30a5d36); the first call applies the settings, later ones do nothing.

Louder Esparagus (W5500, PSRAM), 15-band bi-amp EQ stored, develop against the change: the same
30 EQ gains are restored at the first playback (9.8 s after boot both times). Free internal heap
before the first playback 146.4 → 151.4 KB (+4.5 KB), during playback unchanged (the old task had
ended by then). The main task (3 KB) runs the restore now: its lowest free stack stayed 868 B, the
same as develop's lowest in the `test/ethstress` runs, and was reached during init before the
restore. Two stops and restarts (idle stream and back, 44.1 then 48 kHz): the codec started
three times, the settings were applied only at the first start.

## Player start at the largest buffers, ESP32-S3 without PSRAM
The S3 (WT32-SC01 Plus built without PSRAM) aborted at its largest buffers, right after the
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
here lacks PSRAM (all Sonocotta S3 boards have it), so it is for custom builds only.

## libFLAC 1.5.0
libFLAC 1.5.0 (was 1.3.3) has the oss-fuzz fixes for malformed
frames (heap overflow when a frame's predictor order is larger than its blocksize, `2f209573`,
also `79e462fb`, `1bec35e3`, `0e1535cc`, `c65ef589`). Stock 1.5.0 cost ~2 KB heap and 2.3 KB
`http` stack (overflowing the 4 KB stack without Opus); two patches in
`components/flac/CMakeLists.txt` turn that into a saving (see `components/flac/README.md`):
at most 2 channels (`FLAC__Frame` 3504 → 912 B, the decoder keeps two) and no silence for
missing frames (a `FLAC__Frame` on the stack, `calloc()` in the audio path). ADAU1961, FLAC
44.1 kHz, 750 ms: free heap during playback +3.4 KB vs 1.3.3, `http` stack peak unchanged,
static RAM/IRAM unchanged, flash +5 KB, no resyncs with stalls. PC test with ASan: 3/8-channel
frames rejected, no silence on a gap, 80,000 corrupted streams without a memory error.
Details of the patches: [components/flac/README.md](../components/flac/README.md).
