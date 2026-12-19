# Network measurements

Open network work is in [TODO.md](../TODO.md#21-network).

## Dead link detection
With no data from the server for 5 s (the client sends a time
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

## Wrong AP after a restart
in 3 early test restarts the ADAU1961 board joined an AP at −73 dBm
instead of the one at −51 dBm (same SSID, both channel 6); its time round trip was then 3.3 ms
instead of 1.5 ms and its playback moved ~300–400 µs. Those joins took 2.5–4.5 s longer, like
the joins after a reset without leaving the AP: with PMF (WPA3) the AP rejects the first
association while it checks the old one. Not reproduced in ~100 later restarts (with the APLL
image, while playing, staggered with a second board, the original test sequence). Changed
anyway: the station retries the strongest AP twice before it moves on (`failure_retry_cnt`),
and leaves the AP before `esp_restart()` and waits for the confirmation. The driver's join
steps are logged at INFO now; check them if it happens again.
