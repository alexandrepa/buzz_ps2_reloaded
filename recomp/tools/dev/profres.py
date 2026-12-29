"""Resolves a PS2X_PROFILE profile (ps2_profile.txt): runner symbols (nm), RenderWare names from port/ (or .h/) rw_symbols.csv.
Usage: profres.py ps2_profile.txt [N] [--exe RUNNER] [--summary]
  --summary: one line per category (RenderWare, game outside RenderWare, native runtime, libraries) + the top N entries."""
import sys, os, re, csv, bisect, subprocess, collections
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
args = [a for a in sys.argv[1:] if a != '--summary']; summary = '--summary' in sys.argv
exe = os.path.join(os.environ.get('BUZZ_BUILD') or os.path.join(os.environ.get('BUZZ_EXT') or os.path.join(ROOT, 'ext', 'PS2Recomp'), 'out', 'build-rt'),
                   'ps2xRuntime', 'ps2EntryRunner')
if '--exe' in args:
    i = args.index('--exe'); exe = args[i + 1]; del args[i:i + 2]
top = int(args[1]) if len(args) > 1 else (8 if summary else 40)

rw = []  # (address, end, name) sorted; size in bytes
sym = os.path.join(ROOT, 'port', 'rw_symbols.csv')  # committed; otherwise the raw rwsig output
if not os.path.exists(sym):
    sym = os.path.join(ROOT, '.h', 'rw_symbols.csv')
if os.path.exists(sym):
    rw = sorted((int(r['adresse'], 16), int(r['adresse'], 16) + int(r['taille']), r['nom']) for r in csv.DictReader(open(sym)))
starts = [r[0] for r in rw]
def rw_name(addr):
    i = bisect.bisect_right(starts, addr) - 1
    return rw[i][2] if i >= 0 and addr < rw[i][1] else None

pcs = []; other = []
for line in open(args[0]):
    p = line.split()
    if p[0] in ('thread', 'lib', 'caller', 'pair'):
        other.append(line.rstrip()); continue
    pcs.append((p[0], int(p[1])))
# symbol table rather than addr2line: the enclosing function, not the inlined one (_mm_*, Ps2FastRead32)
nm = []
for line in subprocess.run(['nm', '-C', '--defined-only', exe], capture_output=True, text=True).stdout.splitlines():
    p = line.split(' ', 2)
    if len(p) == 3 and p[1] in 'tTwW':
        nm.append((int(p[0], 16), p[2]))
nm.sort(); nm_addr = [a for a, _ in nm]
def native_name(pc):
    i = bisect.bisect_right(nm_addr, pc) - 1
    return nm[i][1] if i >= 0 else '??'
agg = collections.Counter(); cat = collections.Counter()
for a, c in pcs:
    fn = native_name(int(a, 16))
    m = re.search(r'\b(FUN|entry)_([0-9a-f]{8})(?![0-9a-f])', fn)
    if m:
        name = rw_name(int(m.group(2), 16))
        if name:
            fn = f'{name} ({m.group(0)})'; cat['RenderWare'] += c
        else:
            fn = m.group(0); cat['game, non-RW'] += c
    else:
        fn = re.sub(r'\(.*', '', fn.replace('(anonymous namespace)', '{anon}')); cat['native runtime'] += c
    agg[fn[:110]] += c
libs = [l for l in other if l.startswith('lib')]
cat['libraries'] = sum(int(l.split()[1]) for l in libs)
tot = sum(agg.values()) + cat['libraries']
if not tot:
    sys.exit('empty profile')
if summary:
    print(f'{tot} samples : ' + ' '.join(f'{k}={100 * v / tot:.1f}%' for k, v in cat.most_common()))
    print(' | '.join(f'{100 * c / tot:.1f}% {fn}' for fn, c in agg.most_common(top)))
    libtop = sorted(libs, key=lambda l: -int(l.split()[1]))[:3]
    print('libraries: ' + ' | '.join(f'{100 * int(l.split()[1]) / tot:.1f}% {os.path.basename(l.split(None, 2)[2])}' for l in libtop))
    sys.exit()
print('total', tot)
for l in other:
    if l.startswith('thread'): print(l)
for fn, c in agg.most_common(top):
    print('%6d %5.1f%% %s' % (c, 100 * c / tot, fn))
for l in sorted(libs, key=lambda l: -int(l.split()[1]))[:10]:
    print(l)
