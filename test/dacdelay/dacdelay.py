#!/usr/bin/env python3
"""Measure a board's DAC delay with a PC sound card (see README.md).

The firmware (CONFIG_SNAPCLIENT_DAC_DELAY_MARKER) pulses a GPIO at the time the player computed for
each click of the click44/click48 stream to leave the I2S pin. One sound card input records that
pulse, the other the DAC output. The time from the pulse's rising edge to the click's peak is the
DAC's delay.

Both inputs pass the same ADC: the marker's edge (a step) comes out as the ADC's step response, the
click (an impulse through the DAC) as the DAC's response convolved with the ADC's impulse response.
So the script compares the peak of the marker's derivative (the ADC impulse response) with the peak
of the click: the ADC's own delay cancels, and what is left is the DAC's delay to its peak.

usage:
  dacdelay.py record SECONDS OUT.wav [--device hw:1,0] [--rate 48000]
  dacdelay.py analyze IN.wav [--marker left|right|auto]
  dacdelay.py run SECONDS [--wav OUT.wav] ...    record, then analyze
  dacdelay.py selftest                           synthetic recording with a known delay
"""
import argparse
import subprocess
import sys
import tempfile
import wave

import numpy as np

UP = 64           # interpolation factor around each event
HALF = 24         # samples on each side of an event that get interpolated


def load(path):
    w = wave.open(path)
    if w.getnchannels() != 2 or w.getsampwidth() != 2:
        sys.exit(f"{path}: need 16-bit stereo")
    rate = w.getframerate()
    x = np.frombuffer(w.readframes(w.getnframes()), np.int16).reshape(-1, 2) / 32768.0
    return rate, x


def interp_peak(sig, i):
    """Time (in samples, fractional) of the largest |value| near index i, band-limited
    interpolation of sig[i-HALF : i+HALF] by UP."""
    a, b = max(i - HALF, 0), min(i + HALF, len(sig))
    seg = sig[a:b] * np.hanning(b - a)
    n = len(seg)
    X = np.fft.rfft(seg)
    y = np.fft.irfft(X, n * UP) * UP
    k = int(np.argmax(np.abs(y[: (n - 1) * UP])))
    if 0 < k < len(y) - 1:  # parabola through the top three points
        y0, y1, y2 = abs(y[k - 1]), abs(y[k]), abs(y[k + 1])
        den = y0 - 2 * y1 + y2
        k = k + (0.5 * (y0 - y2) / den if den != 0 else 0.0)
    return a + k / UP


def marker_edges(m, rate):
    """Rising edges of the marker pulse: first of each group of derivative peaks (rise, then
    fall a pulse length later). Returns fractional sample positions of the derivative peaks."""
    d = np.diff(m)
    thr = 0.3 * np.max(np.abs(d))
    idx = np.flatnonzero(np.abs(d) > thr)
    edges, last = [], -10**9
    gap = int(0.03 * rate)  # pulses are 100 ms apart, a pulse is at most 20 ms long
    for i in idx:
        if i - last > gap:
            j = i + int(np.argmax(np.abs(d[i:i + 4])))  # top of this peak
            edges.append(interp_peak(d, j) + 0.5)  # diff[k] sits between k and k+1
        last = i
    return np.array(edges)


def analyze_pair(x, rate, mch):
    m, c = x[:, mch], x[:, 1 - mch]
    c = c - np.convolve(c, np.ones(64) / 64, mode="same")  # remove hum and DC
    edges = marker_edges(m, rate)
    out = []
    for e in edges:
        a, b = int(e - 0.002 * rate), int(e + 0.010 * rate)
        if a < HALF or b > len(c) - HALF:
            continue
        win = np.abs(c[a:b])
        j = a + int(np.argmax(win))
        noise = np.median(np.abs(c[max(a - int(0.02 * rate), 0):a])) + 1e-9
        if win.max() < 8 * noise:
            continue  # no click near this edge
        out.append((interp_peak(c, j) - e) / rate * 1e6)
    return np.array(out), len(edges)


def analyze(path, marker="auto", quiet=False):
    rate, x = load(path)
    tries = {"left": 0, "right": 1} if marker == "auto" else {marker: 0 if marker == "left" else 1}
    best = None
    for name, ch in tries.items():
        d, n = analyze_pair(x, rate, ch)
        if len(d) < 5:
            continue
        spread = np.percentile(d, 90) - np.percentile(d, 10)
        if best is None or spread < best[2]:
            best = (name, d, spread, n)
    if best is None:
        sys.exit("no marker pulses with clicks found: check wiring, levels and that the board plays "
                 "click44/click48 at volume 100")
    name, d, spread, n = best
    med = float(np.median(d))
    if not quiet:
        print(f"{path}: {rate} Hz, marker on the {name} input, {len(d)} clicks ({n} marker edges)")
        print(f"DAC delay (marker edge -> click peak): median {med:.1f} us, "
              f"10..90 % {np.percentile(d, 10):.1f} .. {np.percentile(d, 90):.1f} us")
        print(f"  = {med * 44.1e-3:.2f} frames at 44.1 kHz, {med * 48e-3:.2f} frames at 48 kHz")
        if spread > 50:
            print("  wide spread: check the marker level (no clipping, > -40 dBFS) and hum")
    return med


def record(seconds, out, device, rate):
    cmd = ["arecord", "-q", "-D", device, "-f", "S16_LE", "-r", str(rate), "-c", "2",
           "-d", str(seconds), out]
    subprocess.run(cmd, check=True)


def selftest():
    """Synthetic recording: marker steps and clicks band-limited like a 48 kHz ADC, the clicks
    true_us after the edges at random sub-sample positions, plus noise."""
    rate, true_us, fine = 48000, 263.7, 16
    rng = np.random.default_rng(1)
    n = rate * 3
    tf = np.arange(n * fine) / (rate * fine)
    mf = np.zeros(n * fine)
    cf = np.zeros(n * fine)
    for k in range(25):
        e = 0.05 + 0.1 * k + rng.uniform(0, 1 / rate)
        mf += 0.3 * ((tf >= e) & (tf < e + 0.001))
        cf[int(round((e + true_us * 1e-6) * rate * fine))] = 0.4 * fine
    f = np.fft.rfftfreq(n * fine, 1 / (rate * fine))
    band = f < 20000
    marker = np.fft.irfft(np.fft.rfft(mf) * band, n * fine)[::fine]
    click = np.fft.irfft(np.fft.rfft(cf) * band, n * fine)[::fine]
    x = np.stack([click, marker], 1) + 1e-4 * rng.standard_normal((n, 2))
    with tempfile.NamedTemporaryFile(suffix=".wav") as tmp:
        w = wave.open(tmp.name, "w")
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes((np.clip(x, -1, 1) * 32767).astype(np.int16).tobytes())
        w.close()
        med = analyze(tmp.name, quiet=True)
    ok = abs(med - true_us) < 5
    print(f"selftest: true {true_us} us, measured {med:.1f} us: {'OK' if ok else 'FAIL'}")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("record", "run"):
        s = sub.add_parser(name)
        s.add_argument("seconds", type=int)
        if name == "record":
            s.add_argument("out")
        else:
            s.add_argument("--wav", default="dacdelay.wav")
        s.add_argument("--device", default="hw:1,0", help="ALSA capture device (hw:1,0)")
        s.add_argument("--rate", type=int, default=48000, help="capture rate (48000; 96000 if the card can)")
        s.add_argument("--marker", default="auto", choices=["auto", "left", "right"])
    s = sub.add_parser("analyze")
    s.add_argument("wav")
    s.add_argument("--marker", default="auto", choices=["auto", "left", "right"])
    sub.add_parser("selftest")
    a = ap.parse_args()
    if a.cmd == "record":
        record(a.seconds, a.out, a.device, a.rate)
    elif a.cmd == "run":
        record(a.seconds, a.wav, a.device, a.rate)
        analyze(a.wav, a.marker)
    elif a.cmd == "analyze":
        analyze(a.wav, a.marker)
    else:
        sys.exit(selftest())


if __name__ == "__main__":
    main()
