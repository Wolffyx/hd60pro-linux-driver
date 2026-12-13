#!/usr/bin/env python3
"""Offline check of audio_rate_match (src/mz0380-audio.c mz0380_pcm_match).

Mirrors the driver's arithmetic: 1024-frame slots at the card's clock, each
handed over up to JITTER_MS late (the drain worker). A card on the nominal
rate must see no corrections; a card off by PPM must be corrected by about
its drift, in the right direction. Exit 1 on failure.
"""
import random
import sys

RATE, SLOT, DEADBAND, RESET = 48000, 1024, 1536, 1536 * 16


def run(ppm, seconds=600, jitter_ms=25, seed=1):
    rnd = random.Random(seed)
    t0 = None
    given = dropped = repeated = 0
    slot_ns = SLOT / (RATE * (1 + ppm * 1e-6)) * 1e9
    for i in range(1, int(seconds * RATE / SLOT)):
        now = i * slot_ns + rnd.uniform(0, jitter_ms * 1e6)
        if t0 is None:
            t0, given = now, 0
            continue
        given += SLOT
        err = given - int((now - t0) * RATE // 1e9)
        if abs(err) > RESET:
            t0 = None
        elif err > DEADBAND:
            given -= 1
            dropped += 1
        elif err < -DEADBAND:
            given += 1
            repeated += 1
    return dropped, repeated


ok = True
for ppm in (0, 3, 100, -100):
    d, r = run(ppm)
    drift = abs(ppm) * 1e-6 * RATE * 600
    if ppm == 0 or abs(ppm) < 10:
        good = d == 0 and r == 0
    else:
        net = d - r if ppm > 0 else r - d
        good = abs(net - drift) < DEADBAND * 2 and (d == 0 or r == 0)
    print(f"{ppm:+5d} ppm: {d} dropped, {r} repeated (drift {drift:.0f} frames)"
          f" {'ok' if good else 'FAIL'}")
    ok &= good
sys.exit(0 if ok else 1)
