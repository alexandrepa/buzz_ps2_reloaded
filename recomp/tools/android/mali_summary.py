#!/usr/bin/env python3
"""
mali_summary.py - summary of the Mali counters written by the runner (PS2X_MALI_COUNTERS=1) to <files>/mali.csv.

Copies the file from the device (adb exec-out), keeps the last --seconds seconds in which the game advanced (the
measurement window of play.py, the last second dropped) and prints, as a median over those seconds: the value per
second, per logic frame (game_frames, frames shown by the GS) and a few ratios (cycles per pixel, tiles per pass...).
The counters are those of the whole GPU (the system also composites the screen).
With PS2X_GS_SPEC_AB=N (specialization alternated every N s) or PS2X_FPS30_AB=N (30 then 60 frames per second), the
seconds are split by state (columns spec and fps30, the second of each switch dropped) and the states are shown side
by side, with the CPU of the main threads (columns cpu_*, % of one core, median per second).

Usage: tools/android/mali_summary.py [--csv FILE] [--seconds 40] [--all] [--out FILE.csv]
"""
import argparse
import csv
import io
import statistics
import subprocess
import sys

REMOTE = '/sdcard/Android/data/com.buzz.native/files/mali.csv'

KEYS = [
    ('GPU active cycles', 'GPU active cycles'),
    ('Fragment queue active cycles', 'fragment queue active'),
    ('Non-fragment queue active cycles', 'vertex/compute queue active'),
    ('Tiler active cycles', 'tiler active'),
    ('Shader core fragment active cycles', 'core: fragments active'),
    ('Shader core non-fragment active cycles', 'core: vertex/compute active'),
    ('Fragment shading staging buffer active cycles', 'fragment staging buffer active'),
    ('Fragment jobs', 'render passes (fragment jobs)'),
    ('Tiles', 'tiles'),
    ('Killed unchanged tiles', 'tiles killed (unchanged)'),
    ('Tile unit write bytes to L2 memory system', 'tile bytes written'),
    ('Fragment front-end read bytes from external memory', 'fragment front-end: read from external memory'),
    ('Texture unit read bytes from external memory', 'textures: read from external memory'),
    ('Load/store unit read bytes from external memory', 'load/store: read from external memory'),
    ('Output external read bytes', 'external memory read'),
    ('Output external write bytes', 'external memory written'),
    ('Output external read stall cycles', 'external read stalls'),
    ('Output external write stall cycles', 'external write stalls'),
    ('Pixels', 'pixels'),
    ('Rasterized fine quads', 'quads rasterized'),
    ('Shaded coarse quads', 'quads shaded'),
    ('Fragment threads', 'fragment threads'),
    ('Fragment warps', 'fragment warps'),
    ('Partial fragment warps', 'partial fragment warps'),
    ('Arithmetic unit issue cycles', 'ALU cycles'),
    ('Texture unit issue cycles', 'texture cycles'),
    ('Load/store unit issue cycles', 'load/store cycles'),
    ('Varying unit issue cycles', 'varying cycles'),
    ('Early ZS tested quads', 'quads tested early ZS'),
    ('Early ZS killed quads', 'quads killed early ZS'),
    ('Late ZS tested quads', 'quads tested late ZS'),
    ('Late ZS killed quads', 'quads killed late ZS'),
    ('FPK HSR killed quads', 'quads killed FPK'),
    ('Occluding quads', 'occluding quads'),
    ('Non-occluding quads', 'non-occluding quads'),
    ('Fragment queue job dependency wait cycles', 'frag. queue: dependency wait'),
    ('Fragment queue job finish wait cycles', 'frag. queue: finish wait'),
    ('Fragment queue cache flush wait cycles', 'frag. queue: cache flush wait'),
    ('Fragment queue job issue wait cycles', 'frag. queue: issue wait'),
    ('Fragment queue job descriptor read wait cycles', 'frag. queue: descriptor wait'),
    ('Average cycles per pixel', 'cycles per pixel (computed)'),
    ('Fragments per pixel', 'fragments per pixel (computed)'),
]


def load(path):
    if path:
        text = open(path, encoding='utf-8').read()
    else:
        text = subprocess.run(['adb', 'exec-out', 'cat', REMOTE], check=True, capture_output=True).stdout.decode()
    rows = list(csv.reader(io.StringIO(text)))
    header = [h.rsplit(' (', 1)[0] for h in rows[0]]
    data = [[float(x) for x in r] for r in rows[1:] if len(r) == len(header)]
    return text, header, data


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--csv')
    ap.add_argument('--seconds', type=int, default=40)
    ap.add_argument('--all', action='store_true', help='all counters, not only the main ones')
    ap.add_argument('--out', help='local copy of the CSV')
    a = ap.parse_args()
    text, header, data = load(a.csv)
    if a.out:
        open(a.out, 'w', encoding='utf-8').write(text)
    col = {h: i for i, h in enumerate(header)}
    rows = [(p, r) for p, r in zip(data, data[1:]) if r[col['game_frames']] > 0]
    rows = rows[-a.seconds - 1:-1] if len(rows) > a.seconds else rows
    if not rows:
        sys.exit('no second in which the game advanced')
    groups = {'': rows}
    states = [c for c in ('spec', 'fps30') if c in col]

    def state(r):
        return tuple(int(r[col[c]]) for c in states)
    if len({state(r) for _, r in rows}) > 1:
        groups = {' '.join(f'{c}={v}' for c, v in zip(states, k)): [(p, r) for p, r in rows if state(r) == k and state(p) == k]
                  for k in sorted({state(r) for _, r in rows})}
    fixed = [h for h in header if h in ('t_s', 'game_frames', 'vblanks', 'spec', 'fps30') or h.startswith('cpu_')]

    def med(window, name, per_frame=False):
        i = col.get(name)
        if i is None or not window:
            return None
        if per_frame:
            return statistics.median(r[i] / r[col['game_frames']] for _, r in window)
        return statistics.median(r[i] / max(r[col['t_s']] - p[col['t_s']], 1e-3) for p, r in window)

    def fmt(x):
        return '       absent' if x is None else f'{x:13.4g}'
    print('  ' + ' ' * 45 + ''.join(f'{g or "window":>30s}' for g in groups))
    print('  ' + f'{"seconds":45s}' + ''.join(f'{len(w):30d}' for w in groups.values()))
    for name, label in [('game_frames', 'logic frames/s'), ('vblanks', 'VBlank/s')]:
        if name in col:
            print(f'  {label:45s}' + ''.join(f'{fmt(med(w, name)):>30s}' for w in groups.values()))
    for name in fixed:
        if name.startswith('cpu_'):
            i = col[name]
            print(f'  {"CPU " + name[4:] + " (%)":45s}' + ''.join(
                f'{fmt(statistics.median(r[i] for _, r in w) if w else None):>30s}' for w in groups.values()))
    names = [(h, h) for h in header[len(fixed):]] if a.all else KEYS
    print(f'  {"(per second | per frame)":45s}')
    for name, label in names:
        print(f'  {label:45s}' + ''.join(f'{fmt(med(w, name))} {fmt(med(w, name, True))}  ' for w in groups.values()))

    def ratio(w, n, d):
        x, y = med(w, n, True), med(w, d, True)
        return x / y if x is not None and y else float('nan')
    print('ratios (medians per frame):')
    for label, n, d in [('GPU cycles per pixel', 'GPU active cycles', 'Pixels'),
                        ('fragment cycles per thread', 'Shader core fragment active cycles', 'Fragment threads'),
                        ('fragment threads per pixel', 'Fragment threads', 'Pixels'),
                        ('pixels per pass', 'Pixels', 'Fragment jobs'),
                        ('tiles per pass', 'Tiles', 'Fragment jobs'),
                        ('bytes written per tile', 'Tile unit write bytes to L2 memory system', 'Tiles'),
                        ('external memory read per pixel', 'Output external read bytes', 'Pixels'),
                        ('ALU cycles per fragment thread', 'Arithmetic unit issue cycles', 'Fragment threads'),
                        ('share of quads tested late', 'Late ZS tested quads', 'Rasterized fine quads')]:
        print(f'  {label:45s}' + ''.join(f'{ratio(w, n, d):30.3f}' for w in groups.values()))


if __name__ == '__main__':
    main()
