# dacdelay: how long does a DAC take?

Boards play in sync only if the firmware knows how long each DAC takes from its I2S input to its
analog output (the interpolation filter and any processing in the chip). Codec drivers report it
(`audio_codec_get_delay`, see `components/audio_hal`), for example ES8388 12 frames, ADAU1961 25,
PCM5102A 20. This test measures it for a board, with one free GPIO and a PC sound card.

```
board DAC out (one channel)      --> Line In left  (tip)   \
board GPIO --10k--+--             --> Line In right (ring)   > PC sound card, one ADC
                  1k                                        /
                  |
board GND --------+-------------> sleeve (ground)
```

The firmware option `CONFIG_SNAPCLIENT_DAC_DELAY_MARKER` (menu *Snapclient Diagnostics*) pulses the
GPIO at the time the player computed for each click of the `click44`/`click48` test stream to leave
the I2S pin. The sound card records the pulse and the DAC's click together; `dacdelay.py` measures
the time from each pulse edge to the click's peak. Both pass the same ADC, so the sound card's own
delay cancels. Resolution is a few µs.

## What you need

- A free GPIO on the board, reachable on a header (13 on the LyraT's JTAG header: set its DIP
  switch to JTAG first).
- A stereo 3.5 mm plug with two leads (a Y cable used backwards), two resistors (10 kΩ, 1 kΩ):
  the divider brings the 3.3 V pulse down to ~0.3 V for the line input.
- The PC's **Line In** (not Mic, which is mono with bias), set up as in
  [`test/sync/README.md`](../sync/README.md#sound-card-setup).
- A **line or headphone output** of the board. **Never** connect a speaker amplifier output
  directly: bridged outputs can damage the sound card. For boards with only an amplifier, see
  [Boards with only an amplifier output](#boards-with-only-an-amplifier-output).
- `snapserver`, `ffmpeg`, `arecord`, python3 with numpy.

## Steps

1. Build and flash a test image with the marker:
   ```
   CONFIG_SNAPCLIENT_DAC_DELAY_MARKER=y
   CONFIG_SNAPCLIENT_DAC_DELAY_MARKER_GPIO=13
   ```
   At playback start the board logs `DAC delay marker on GPIO13 (test option)`, and
   `output latency ... codec N us` with the delay its driver reports now.
2. Check the analysis on a synthetic recording:
   ```sh
   python3 test/dacdelay/dacdelay.py selftest
   ```
3. Start the test server, point the board at it and play the click stream at volume 100:
   ```sh
   test/netsim/testserver.sh 750 &
   test/netsim/client.py point BOARD_IP PC_IP 1704
   test/netsim/client.py stream click44 --client BOARD_IP --volume 100
   ```
   `click44` is one full-scale sample on the left channel every 100 ms, silence otherwise. Use the
   board's left output, or both channels into the tip if the board has only a mono output. Turn
   off DSP effects (EQ filters add their own delay).
4. Record 20 s and analyze:
   ```sh
   python3 test/dacdelay/dacdelay.py run 20 --wav dac.wav
   ```
   ```
   dac.wav: 48000 Hz, marker on the right input, 199 clicks (200 marker edges)
   DAC delay (marker edge -> click peak): median 264.1 us, 10..90 % 258.3 .. 270.2 us
     = 11.65 frames at 44.1 kHz, 12.68 frames at 48 kHz
   ```
   Repeat with `click48`: a delay that is a fixed number of frames (most DAC filters) gives the
   same frame count at both rates.
5. Afterwards: `test/netsim/client.py restore BOARD_IP`, stop the server, flash a normal image.

## Boards with only an amplifier output

Class-D amplifiers (TAS5805M, MAX98357A, ...) drive the speaker bridged. Neither speaker terminal
is ground: each sits at about half the supply voltage, with a PWM carrier of several hundred kHz
on top. A scope's ground clip or the sound card's ground on either terminal shorts that output to
ground and can damage the amplifier, the sound card or the PC's USB port.

**Scope (best):** both probe grounds on the board's GND, never on a speaker terminal. Probe 1 on
OUT+, probe 2 on OUT−, and the math function shows OUT+ − OUT−. Trigger on the marker GPIO (third
channel or external trigger). Turn on bandwidth limit or averaging against the carrier.

**Sound card, one output leg:** with the modulation these amplifiers use, each leg alone carries
half the audio on top of its DC midpoint, so OUT+ against the board's GND is enough. Block the DC,
divide and filter out the carrier:

```
OUT+ --||--10k--+--1k--+---------> Line In left  (tip)
      1 uF      |      |
               1k    4.7nF
                |      |
board GND ------+------+---------> sleeve (ground)
marker GPIO as above ------------> Line In right (ring)
```

- Measure the DC on OUT+ first (about half the supply) and use a capacitor rated well above it
  (film, ≥ 25 V for a 24 V supply).
- The low-pass delays by its time constant, (1 kΩ + 10 kΩ ‖ 1 kΩ) × 4.7 nF ≈ 9 µs: subtract that
  from the result.
- OUT− stays on the speaker only. The speaker can stay connected; the click is a loud tick. Lower
  the volume if the input clips: the delay doesn't depend on it.
- `dacdelay.py` works unchanged.

**Microphone (rough):** a microphone 1–2 cm from the speaker cone, into the left channel of a
stereo input (a PC's Mic input is mono, so this needs a USB audio interface). Sound takes ~29 µs
per cm: measure the distance and subtract it. The speaker adds its own delay, so expect ±20–50 µs:
enough to tell a 3.5-frame filter from a 20-frame one, not to calibrate.

Amplifiers with their own DSP (the TAS5805M has EQ biquads): measure with the EQ **flat or off**
first, at 44.1 and 48 kHz. That is the fixed delay of the chip's processing chain and the value
for the driver. An EQ adds no constant delay: its biquads shift the phase mostly around their own
frequencies, so the click's peak moves by an amount that depends on the setting. Measure one or
two typical presets too, to see how far it moves. Less than ~10 µs can be ignored; more is a
per-setup correction (`CONFIG_OUTPUT_DELAY_ADJUST_US`), not a driver value.

## Using the result

- Compare with `codec N us` in the board's log. A difference of more than ~10 µs is worth fixing.
- For a new DAC, report the delay in frames from its driver's `audio_codec_get_delay` (it gets the
  sample rate). If a DAC needs different values per rate or mode, measure each.
- `CONFIG_OUTPUT_DELAY_ADJUST_US` (menu *Audio Board*) adds a fixed amount on top, for a board whose
  analog path (amplifier, filter) adds delay the codec driver can't know.

## Limits

- The marker is placed by the player's own timing model, which on the plain ESP32 with 16-bit data
  was checked with a scope against the I2S data line (±12 µs). Other chips (ESP32-S3, C3, ...) and
  24/32-bit data have their own I2S FIFO lead that is not measured yet
  (`I2S_TX_LEAD_FRAMES_16BIT` in `player.c`); there the result includes that error. A scope on the
  marker GPIO and the I2S data line measures it: the data's first bit should come with the pulse.
- The "delay" is to the click's peak. For DACs with a linear-phase filter that is the group delay;
  for minimum-phase filters (some low-latency modes) it is somewhat earlier than the bulk of the
  response.
- The scope works too: trigger on the marker, read the delay to the middle of the click's peak.
