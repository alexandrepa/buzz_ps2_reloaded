import os, sys, subprocess, collections
exe = os.path.join(os.environ.get('BUZZ_BUILD', os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../ext/PS2Recomp/out/build-rt')), 'ps2xRuntime/ps2EntryRunner')
raw = [l.split() for l in open(sys.argv[1]) if l.strip()]
import collections as C
tids = C.Counter(r[0] for r in raw)
print('tids', tids.most_common(4))
main = tids.most_common(1)[0][0]
stacks = [r[1:] for r in raw if r[0] == main] if len(sys.argv) < 4 else [r[1:] for r in raw if r[0] != main]
addrs = sorted({a for s in stacks for a in s})
out = subprocess.run(['addr2line','-f','-C','-e',exe] + ['0x'+a for a in addrs], capture_output=True, text=True).stdout.split('\n')
name = {}
for i,a in enumerate(addrs):
    n = out[2*i]
    if n == '??': n = '?' + a
    name[a] = n.split('(')[0][:70]
incl = collections.Counter(); chains = collections.Counter()
for s in stacks:
    fr = [name[a] for a in s[1:]]  # skip handler frame
    # drop signal trampoline frames
    for f in set(fr): incl[f] += 1
    chains[' < '.join(fr[1:5])] += 1
N = len(stacks); print('samples', N)
for f,c in incl.most_common(int(sys.argv[2]) if len(sys.argv)>2 else 50): print('%6d %5.1f%% %s' % (c, 100*c/N, f))
print('--- chains')
for f,c in chains.most_common(30): print('%6d %5.1f%% %s' % (c, 100*c/N, f[:200]))
