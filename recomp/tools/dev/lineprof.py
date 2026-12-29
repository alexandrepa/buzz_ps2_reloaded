import os, sys, subprocess, collections
exe = os.path.join(os.environ.get('BUZZ_BUILD', os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../ext/PS2Recomp/out/build-rt')), 'ps2xRuntime/ps2EntryRunner')
pcs = []
for line in open(sys.argv[1]):
    p = line.split()
    if p[0] in ('thread','lib','caller'): continue
    pcs.append((p[0], int(p[1])))
out = subprocess.run(['addr2line','-f','-C','-e',exe] + ['0x'+a for a,_ in pcs], capture_output=True, text=True).stdout.split('\n')
agg = collections.Counter(); tot=0
filt = sys.argv[2] if len(sys.argv)>2 else ''
for i,(a,c) in enumerate(pcs):
    fn, loc = out[2*i], out[2*i+1]
    tot += c
    if filt in loc or filt in fn:
        agg[loc.split('/')[-1].split(' ')[0]] += c
for k,c in agg.most_common(int(sys.argv[3]) if len(sys.argv)>3 else 40):
    print('%6d %5.1f%% %s' % (c, 100*c/tot, k))
