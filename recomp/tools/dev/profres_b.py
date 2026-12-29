import os, sys, subprocess, collections
exe = os.path.join(os.environ.get('BUZZ_BUILD', os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../ext/PS2Recomp/out/build-rt')), 'vu1bench')
pcs = []; other = []
for line in open(sys.argv[1]):
    p = line.split()
    if p[0] in ('thread','lib','caller'):
        other.append(line.rstrip()); continue
    pcs.append((p[0], int(p[1])))
out = subprocess.run(['addr2line','-f','-C','-e',exe] + ['0x'+a for a,_ in pcs], capture_output=True, text=True).stdout.split('\n')
agg = collections.Counter()
for i,(a,c) in enumerate(pcs):
    fn = out[2*i]
    agg[fn[:110]] += c
tot = sum(agg.values()) + sum(int(l.split()[1]) for l in other if l.startswith('lib'))
print('total', tot)
for l in other:
    if l.startswith('thread'): print(l)
for fn,c in agg.most_common(int(sys.argv[2]) if len(sys.argv)>2 else 40):
    print('%6d %5.1f%% %s' % (c, 100*c/tot, fn))
for l in sorted([l for l in other if l.startswith('lib')], key=lambda l:-int(l.split()[1]))[:10]:
    print(l)
