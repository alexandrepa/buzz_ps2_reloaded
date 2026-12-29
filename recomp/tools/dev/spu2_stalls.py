#!/usr/bin/env python3
"""spu2_stalls.py LOG: SPU2 AutoDMA guard waits (audio gaps) per opened PSS video, from a log produced with
PS2X_SPU2_STALL_LOG=1. "stale replays": waits that ended without the block being rewritten (250 ms, or 20 ms and two
BlockTransStatus polls). Each segment runs from one video opening to the next (or to the end)."""
import re, sys
lines = open(sys.argv[1], errors='replace').read().splitlines()
t = None; segs = []; cur = None
for l in lines:
    m = re.search(r'\[spu-stall\] ([0-9.]+)', l)
    if m: t = float(m.group(1))
    m = re.search(r'sceCdSearchFile:ok\] path="([^"]+)"', l)
    if m and t is not None:
        cur = {'name': m.group(1).split('\\')[-1], 't0': t, 'n': 0, 'frames': 0, 'replay': 0, 'writes': 0}; segs.append(cur)
    if cur is None: continue
    m = re.search(r'resume chunk \d+ after (\d+) frames', l)
    if m:
        f = int(m.group(1)); cur['n'] += 1; cur['frames'] += f; cur['replay'] += f >= 12000 or '(stale)' in l
    if '] ' in l and ' write off=' in l: cur['writes'] += 1
    cur['t1'] = t
for s in segs:
    print(f"{s['name']:18s} {(s['t1']-s['t0'])/1000:6.1f} s  writes {s['writes']:5d}  gaps {s['n']:3d}  silence {s['frames']/48000:5.2f} s  stale replays {s['replay']}")
