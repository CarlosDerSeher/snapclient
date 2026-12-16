#!/usr/bin/env python3
"""Check a serial log from a CONFIG_SNAPCLIENT_TEST_I2S_NO_CALLBACK=N build.

usage: check_log.py LOG N [--max-age-us US]

Passes when the log, from its last boot on, shows N injected initial syncs that each give up
("no I2S DMA callback, retrying") without starting playback, followed by a normal initial sync
whose residual start error is at most --max-age-us (default 500), and no hard resync after it
(log at least ~20 s of playback). Exit code 0 = pass, 1 = fail.
"""
import argparse
import re
import sys

IGNORE = re.compile(r"test: ignoring I2S DMA callbacks \((\d+) of (\d+)\)")
RETRY = re.compile(r"initial sync: no I2S DMA callback, retrying")
SYNCED = re.compile(r"initial sync: (-?\d+) frames of silence, (-?\d+) skipped")
AGE = re.compile(r"initial sync age: (-?\d+)us")
HARD = re.compile(r"RESYNCING HARD")
BOOT = re.compile(r"rst:0x|ets [A-Z][a-z]{2} +\d")

ap = argparse.ArgumentParser()
ap.add_argument("log")
ap.add_argument("n", type=int)
ap.add_argument("--max-age-us", type=int, default=500)
a = ap.parse_args()

lines = open(a.log, errors="replace").read().splitlines()
boots = [i for i, l in enumerate(lines) if BOOT.search(l)]
lines = lines[boots[-1]:] if boots else lines

injected = 0      # injected attempts seen
pending = False   # an injected attempt that hasn't given up yet
errors = []
age = None
hard_after = 0    # hard resyncs after the normal sync
for l in lines:
    if isinstance(age, int):
        hard_after += bool(HARD.search(l))
        continue
    if m := IGNORE.search(l):
        if pending:
            errors.append(f"attempt {injected} didn't give up before the next one")
        injected = int(m.group(1))
        pending = True
    elif RETRY.search(l):
        if not pending:
            errors.append("retry without an injected attempt (real DMA callback failure?)")
        pending = False
    elif SYNCED.search(l):
        if pending:
            errors.append(f"attempt {injected} started playback without DMA callbacks")
            pending = False
        elif injected == a.n:
            age = "pending"
    elif age == "pending" and (m := AGE.search(l)):
        age = int(m.group(1))

if injected != a.n:
    errors.append(f"{injected} injected attempts, expected {a.n}")
if age is None or age == "pending":
    errors.append("no normal initial sync after the injected ones")
elif abs(age) > a.max_age_us:
    errors.append(f"start error {age} us, more than {a.max_age_us} us")

if hard_after:
    errors.append(f"{hard_after} hard resync(s) after the sync (a gap in the chunk queue?)")

for e in errors:
    print("FAIL:", e)
if errors:
    sys.exit(1)
print(f"PASS: {a.n} attempts without DMA callbacks gave up, then synced with {age} us start error")
