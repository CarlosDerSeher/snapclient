# i2sfault: initial sync without I2S DMA callbacks

The player times the start of playback from the I2S driver's DMA callbacks (`on_sent`). If none
arrives within 500 ms of starting I2S, the start can't be timed. The player must then give up
the attempt, stay muted, flush the chunk queue and try again, instead of starting playback at an
unknown time. This test fakes that failure and checks the recovery.

`CONFIG_SNAPCLIENT_TEST_I2S_NO_CALLBACK=N` (menu *Diagnostics*) makes the first N initial syncs
after boot ignore the DMA callbacks. Each must log

```
W PLAYER: test: ignoring I2S DMA callbacks (1 of 3)
E PLAYER: initial sync: no I2S DMA callback, retrying
```

and attempt N+1 syncs normally. `check_log.py` checks a serial log for exactly that: N attempts
that give up without starting playback, then a normal sync with a small start error, and no
hard resync afterwards. A hard resync a few seconds in means the queue had a gap: while the
player waited, the pool filled and the decoder dropped the newest chunks.

## Run

From the repository root, with a board and the test server from `test/netsim/` (here the
ADAU1961 board, whose config is the root `sdkconfig`):

1. Build with the fault on, e.g. N = 3:
   ```sh
   B=/path/to/build-i2sfault
   echo CONFIG_SNAPCLIENT_TEST_I2S_NO_CALLBACK=3 > $B.defaults
   idf.py -B $B -D SDKCONFIG=$B/sdkconfig -D "SDKCONFIG_DEFAULTS=$PWD/sdkconfig;$B.defaults" build
   ```
2. Start the test server, flash, log, point the board at the server (port 1704, no proxy):
   ```sh
   test/netsim/testserver.sh 750 &
   TTY=/dev/serial/by-id/... test/netsim/flash.sh $B
   test/netsim/serial_log.py /dev/serial/by-id/... i2sfault.log &
   test/netsim/client.py point BOARD PC_IP 1704
   ```
3. After ~30 s of playback:
   ```sh
   test/i2sfault/check_log.py i2sfault.log 3
   ```
   It checks the log from the last boot on and exits 0 on `PASS`.
4. Flash a build without the option and run `test/netsim/client.py restore BOARD`.

## Results

ADAU1961 board (plain ESP32, Ethernet), FLAC 44.1 kHz, 750 ms server buffer, N = 3,
2026-12-16: PASS, start error 11 µs, no later resync. Without the queue flush the same run gave
a hard resync of −78 ms (3 chunks, the gap left by 7 dropped chunks) 2.6 s into playback, in 2
of 2 runs.
