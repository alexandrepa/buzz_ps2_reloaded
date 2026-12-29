#!/usr/bin/env python3
"""Coverage of RenderWare names in a PS2X_PROFILE profile: among the recompiled functions of the profile located in the
RenderWare code (from the first to the last function named in rw_symbols.csv), the share that has a name.
Usage: coverage.py PROFILE [--sym port/rw_symbols.csv] [--exe RUNNER] [--top 10]
"""
import sys, os, re, csv, bisect, subprocess, collections
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

def opt(name, default):
    return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else default

prof = sys.argv[1]
sym = opt('--sym', os.path.join(ROOT, 'port', 'rw_symbols.csv'))
exe = opt('--exe', os.path.join(os.environ.get('BUZZ_BUILD') or os.path.join(
    os.environ.get('BUZZ_EXT') or os.path.join(ROOT, 'ext', 'PS2Recomp'), 'out', 'build-rt'), 'ps2xRuntime', 'ps2EntryRunner'))
top = int(opt('--top', 10))

rw = sorted((int(r['adresse'], 16), int(r['taille']), r['nom']) for r in csv.DictReader(open(sym)))
starts = [a for a, _, _ in rw]
lo, hi = rw[0][0], rw[-1][0] + rw[-1][1]
nm = []
for line in subprocess.run(['nm', '-C', '--defined-only', exe], capture_output=True, text=True).stdout.splitlines():
    p = line.split(' ', 2)
    if len(p) == 3 and p[1] in 'tTwW':
        nm.append((int(p[0], 16), p[2]))
nm.sort(); nm_addr = [a for a, _ in nm]
samples = collections.Counter()
for line in open(prof):
    p = line.split()
    if p[0] in ('thread', 'lib', 'caller'):
        continue
    i = bisect.bisect_right(nm_addr, int(p[0], 16)) - 1
    m = re.search(r'\b(?:FUN|entry)_([0-9a-f]{8})(?![0-9a-f])', nm[i][1]) if i >= 0 else None
    if m:
        samples[int(m.group(1), 16)] += int(p[1])

def name(a):
    i = bisect.bisect_right(starts, a) - 1
    return rw[i][2] if i >= 0 and a < rw[i][0] + rw[i][1] else None

inside = {a: c for a, c in samples.items() if lo <= a < hi}
named = {a: c for a, c in inside.items() if name(a)}
n, s = len(inside), sum(inside.values())
print('RenderWare code 0x%x-0x%x: %d/%d profile functions named (%.1f %%), %.1f %% of samples'
      % (lo, hi, len(named), n, 100 * len(named) / max(n, 1), 100 * sum(named.values()) / max(s, 1)))
miss = sorted(((c, a) for a, c in inside.items() if a not in named), reverse=True)[:top]
if miss:
    def near(a):
        i = bisect.bisect_right(starts, a) - 1
        return '%s+0x%x' % (rw[i][2], a - rw[i][0]) if i >= 0 else '?'
    print('unnamed: ' + ' | '.join('0x%x (%d, %s)' % (a, c, near(a)) for c, a in miss))
