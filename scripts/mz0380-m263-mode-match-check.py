#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# M263: offline check of the MST3367 mode table. Parses mst3367_modes[] from
# src/mz0380-mst3367-signal.c, replays mst3367_in_range()/mst3367_match_mode()
# and matches the counter values each mode should produce. No hardware.
#
#   scripts/mz0380-m263-mode-match-check.py      # exit 1 on any mismatch
#
# Keep it in step with mst3367_in_range() when that changes.
import re
import sys
from pathlib import Path

src = (Path(__file__).resolve().parent.parent /
       'src/mz0380-mst3367-signal.c').read_text()
start = src.index('mst3367_modes[] = {')
table = src[start:src.index('};', start)]
rows = [(m.group(1), *map(int, m.groups()[1:9]), m.group(10) == 'true')
        for m in re.finditer(r'\{\s*V4L2_DV_BT_CEA_(\w+),' + r'\s*(\d+),' * 8 +
                             r'\s*(true|false)', table)]


def in_range(e, h, v, hp, vp, il):
    _, hmin, hmax, vmin, vmax, hpmin, hpmax, vpmin, vpmax, eil = e
    if not (hmin <= h <= hmax and hpmin <= hp <= hpmax and vpmin <= vp <= vpmax):
        return False
    if vmin <= v <= vmax:
        return il == eil
    return eil and not il and v * 2 + 1 >= vmin and v * 2 <= vmax


def match(h, v, hp, vp, il):
    for scale in (lambda x: x, lambda x: x * 3 // 2, lambda x: x * 6 // 5):
        for e in rows:
            if in_range(e, scale(h), v, hp, vp, il):
                return e[0]
    return None


# (htotal, vtotal, hperiod [100 Hz], vperiod [0.1 Hz], interlaced) -> mode
CASES = [
    ((2200, 1125, 675, 599, False), '1920X1080P60'),   # x1 clock domain
    ((3300, 1125, 337, 300, False), '1920X1080P30'),
    ((3960, 1125, 281, 250, False), '1920X1080P25'),
    ((3300, 1125, 337, 599, True), '1920X1080I60'),    # frame-counted
    ((3300, 562, 337, 599, False), '1920X1080I60'),    # field-counted
    ((3960, 1125, 281, 500, True), '1920X1080I50'),
    ((858, 525, 315, 599, False), '720X480P59_94'),
    ((864, 625, 312, 500, False), '720X576P50'),
    ((800, 525, 315, 599, False), None),               # 640x480: unsupported
]

fails = 0
for sample, want in CASES:
    got = match(*sample)
    print(f'{sample} -> {got}' + ('' if got == want else f'   !! want {want}'))
    fails += got != want
print('PASS' if not fails else f'{fails} FAILED')
sys.exit(1 if fails else 0)
