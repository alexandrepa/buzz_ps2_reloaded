#!/usr/bin/env python3
"""Address profile of another Buzz! game (same engine, code at other addresses); see docs/NEW_GAME.md.

    tools/port/profile.py TARGET_ELF [--family FAMILY | -o games/FAMILY/SERIAL.profile] [--symbols DIR] [--report]
    tools/port/profile.py --check-runtime      # name table = runtime defaults (game_profile.h)

Each name in tools/port/profile_names.csv has an address in the reference game (Buzz! Le Plus Malin des Français,
SCES_553.86: disc/SCES_553.86 and port/functions.csv). It is located in the target ELF:
  - code: masked fingerprint of the reference function that contains it (lui/addiu/ori immediates, loads, and j/jal
    targets masked; offsets on $sp kept), searched in the target code; the address keeps its offset inside the
    function (a 16-instruction prefix is accepted only for a function start);
  - data: the instructions that build it in the reference code (lui + immediate pair, or $gp-relative access), re-read
    at the same place in the matching target function; all re-read values must agree.
--symbols DIR: rw_symbols.csv and rw_data.csv of the target (tools/rwsig); every rw.X name found there is compared.
An unresolved name is written as a comment: the runtime gives it 0 and disables the feature that depends on it."""
import argparse, bisect, csv, glob, os, re, struct, sys
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
NAMES = os.path.join(ROOT, 'tools/port/profile_names.csv')
HEADER = os.path.join(ROOT, 'ext/PS2Recomp/ps2xRuntime/src/lib/game_profile.h')


def load_names(path=NAMES):
    return [(r['nom'], int(r['adresse_fr'], 16), r['usage'], r['description']) for r in csv.DictReader(open(path))]


def runtime_defaults(path=HEADER):
    """{name: address} of kDefaults in game_profile.h"""
    body = open(path).read().split('kDefaults[] = {', 1)[1].split('};', 1)[0]
    return {m.group(1): int(m.group(2), 16) for m in re.finditer(r'\{"([^"]+)",\s*0x([0-9a-fA-F]+)u?\}', body)}


class Elf:
    def __init__(self, path):
        d = open(path, 'rb').read()
        self.entry, = struct.unpack_from('<I', d, 0x18)
        phoff, = struct.unpack_from('<I', d, 0x1c); phnum, = struct.unpack_from('<H', d, 0x2c)
        for i in range(phnum):
            t, off, va, pa, fsz, msz = struct.unpack_from('<6I', d, phoff + 32 * i)
            if t == 1:
                self.base, self.size, img = va, msz, d[off:off + fsz]
                break
        else:
            raise SystemExit(f'{path}: no LOAD segment')
        shoff, = struct.unpack_from('<I', d, 0x20); shnum, = struct.unpack_from('<H', d, 0x30); shstr, = struct.unpack_from('<H', d, 0x32)
        hdr = lambda i: struct.unpack_from('<10I', d, shoff + 40 * i)
        so = hdr(shstr)[4]; text_end = None
        for i in range(shnum):
            h = hdr(i)
            if d[so + h[0]:d.index(b'\0', so + h[0])] == b'.text':
                text_end = h[3] + h[5]
        self.text_end = text_end
        self.w = np.frombuffer(img[:len(img) // 4 * 4], '<u4')
        n = (text_end - self.base) // 4
        w = self.w[:n].astype(np.uint32)
        op, rs = w >> 26, (w >> 21) & 31
        imm = np.isin(op, list(IMM_OPS)) & (rs != 29)
        self.m = np.where((op == 2) | (op == 3), w & 0xfc000000, np.where(imm, w & 0xffff0000, w)).astype(np.uint32)

    def word(self, a):
        return int(self.w[(a - self.base) // 4])


IMM_OPS = {0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x18, 0x19} | set(range(0x1a, 0x40))
sext = lambda v: v - 0x10000 if v & 0x8000 else v


def find(arr, sig):
    c = np.nonzero(arr[:len(arr) - len(sig)] == sig[0])[0]
    for k in range(1, len(sig)):
        if len(c) == 0:
            break
        c = c[arr[c + k] == sig[k]]
    return c


class Matcher:
    def __init__(self, ref, funcs, tgt):
        self.ref, self.tgt = ref, tgt
        self.funcs = funcs; self.starts = [s for s, _ in funcs]; self.cache = {}

    def func_of(self, a):
        i = bisect.bisect_right(self.starts, a) - 1
        return self.funcs[i] if i >= 0 and self.funcs[i][0] <= a < self.funcs[i][1] else None

    def map_func(self, s, e):
        """(target address of the start of reference function [s, e), reason)"""
        if s in self.cache:
            return self.cache[s]
        r, t = self.ref, self.tgt
        n = min((e - s) // 4, 96); i0 = (s - r.base) // 4
        sig = r.m[i0:i0 + n]; res = None, 'ambiguous in the reference'
        while n <= 400:  # identical functions: extend the fingerprint into the following code
            if len(find(r.m, sig)) == 1:
                c = find(t.m, sig)
                if len(c) == 1:
                    res = t.base + 4 * int(c[0]), 'ok'
                elif len(c) == 0:
                    c = find(t.m, sig[:16])
                    res = (t.base + 4 * int(c[0]), 'prefix') if len(c) == 1 else (None, 'absent')
                else:
                    res = None, f'{len(c)} candidates'
                break
            n += 32; sig = r.m[i0:i0 + n]
        self.cache[s] = res
        return res

    def code(self, a):
        f = self.func_of(a)
        if not f:
            return None, 'outside any known function'
        s, why = self.map_func(*f)
        if s is None:
            return None, why
        if why == 'prefix' and a != f[0]:
            return None, 'function modified'
        return s + (a - f[0]), why

    def data_refs(self, a, gp):
        """(address of the instruction, lo address) pairs that build a: (lui address, lo address) or (gp-relative address, None)"""
        r = self.ref; w = r.w[:len(r.m)].astype(np.int64); out = []
        hi = ((a + 0x8000) >> 16) & 0xffff
        for i in np.nonzero(((w >> 26) == 0x0f) & ((w & 0xffff) == hi))[0]:
            rt = (int(w[i]) >> 16) & 31
            for j in range(i + 1, min(i + 8, len(w))):
                x = int(w[j]); op = x >> 26
                if op in IMM_OPS and op != 0x0f and ((x >> 21) & 31) == rt:
                    if ((hi << 16) + sext(x & 0xffff)) & 0xffffffff == a:
                        out.append((r.base + 4 * int(i), r.base + 4 * j))
                    break
        if gp is not None and -0x8000 <= a - gp < 0x8000:
            ops = np.isin(w >> 26, list(IMM_OPS - {0x0f}))
            for i in np.nonzero(ops & (((w >> 21) & 31) == 28) & ((w & 0xffff) == ((a - gp) & 0xffff)))[0]:
                out.append((r.base + 4 * int(i), None))
        return out

    def data(self, a, ref_gp, tgt_gp):
        vals, refs = set(), self.data_refs(a, ref_gp)
        for ins, lo in refs[:40]:
            f = self.func_of(ins)
            if not f:
                continue
            s, why = self.map_func(*f)
            if s is None or why != 'ok':
                continue
            t_ins = s + ins - f[0]
            if lo is None:
                if tgt_gp is None:
                    continue
                vals.add((tgt_gp + sext(self.tgt.word(t_ins) & 0xffff)) & 0xffffffff)
            else:
                vals.add(((self.tgt.word(t_ins) & 0xffff) << 16) + sext(self.tgt.word(s + lo - f[0]) & 0xffff) & 0xffffffff)
        if len(vals) == 1:
            return vals.pop(), 'ok'
        if vals:
            return None, f'{len(vals)} values'
        return None, f'{len(refs)} refs, functions not found' if refs else 'no reference'


def load_symbols(folder):
    out = {}
    for f in ('rw_symbols.csv', 'rw_data.csv'):
        p = os.path.join(folder, f)
        if os.path.exists(p):
            for r in csv.DictReader(open(p)):
                out.setdefault(r['nom'], int(r['adresse'], 16))
    return out


def build(target, ref_elf, ref_funcs, names):
    ref, tgt = Elf(ref_elf), Elf(target)
    funcs = sorted((int(r['Start'], 16), int(r['End'], 16)) for r in csv.DictReader(open(ref_funcs)))
    mt = Matcher(ref, funcs, tgt)
    fr = dict((n, a) for n, a, _, _ in names)
    ref_gp = fr['game.gp']
    tgt_gp, _ = mt.data(ref_gp, None, None)
    out = {}
    for name, a, usage, _ in names:
        if name == 'game.entry':
            s, why = mt.code(a)
            res = (tgt.entry, 'ok') if s == tgt.entry else (None, f'entry {tgt.entry:#x} != {s and hex(s)}')
        elif name == 'game.gp':
            res = (tgt_gp, 'ok') if tgt_gp is not None else (None, 'not found')
        elif ref.base <= a < ref.text_end:
            res = mt.code(a)
        else:
            res = mt.data(a, ref_gp, tgt_gp)
        out[name] = res
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('target', nargs='?', help='ELF of the target game')
    ap.add_argument('-o', '--output', help='profile to write (default: games/<family>/<ELF name>.profile)')
    ap.add_argument('--family', help='game family for a new profile (folder of games/, e.g. le-plus-malin, schools-quiz)')
    ap.add_argument('--ref-elf', default=os.path.join(ROOT, 'disc/SCES_553.86'))
    ap.add_argument('--ref-funcs', default=os.path.join(ROOT, 'port/functions.csv'))
    ap.add_argument('--names', default=NAMES)
    ap.add_argument('--symbols', help='folder with the target rw_symbols.csv / rw_data.csv, for comparison')
    ap.add_argument('--report', action='store_true', help='one line per name')
    ap.add_argument('--check-runtime', action='store_true', help='compare the name table with the defaults of game_profile.h')
    ap.add_argument('--stubs', metavar='SORTIE', help="carry the reference's port/manual_stubs.toml over to the target's addresses")
    a = ap.parse_args()
    names = load_names(a.names)
    if a.stubs:
        if not a.target:
            ap.error('target ELF missing')
        ref, tgt = Elf(a.ref_elf), Elf(a.target)
        funcs = sorted((int(r['Start'], 16), int(r['End'], 16)) for r in csv.DictReader(open(a.ref_funcs)))
        mt = Matcher(ref, funcs, tgt); kept, lost = [], []
        for name, x in re.findall(r'"([^"@]+)@0x([0-9a-fA-F]+)"', open(os.path.join(ROOT, 'port/manual_stubs.toml')).read()):
            v, why = mt.code(int(x, 16))
            (kept if v is not None and why == 'ok' else lost).append((name, v, why))
        open(a.stubs, 'w').write(f'# Hand-named stubs for SCES_553.86, carried over to {os.path.basename(a.target)} '
                                 '(tools/port/profile.py --stubs)\nstubs = [\n'
                                 + ''.join(f'  "{n}@0x{v:08X}",\n' for n, v, _ in kept) + ']\n')
        print(f'manual stubs: {len(kept)} carried over, {len(lost)} not found'
              + ''.join(f'\n  {n}: {why}' for n, _, why in lost))
        return 0
    if a.check_runtime:
        rt = runtime_defaults(); tab = {n: x for n, x, _, _ in names}; bad = 0
        for n in sorted(set(rt) | set(tab)):
            if rt.get(n) != tab.get(n):
                bad += 1; print(f'mismatch {n}: runtime {rt.get(n) and hex(rt[n])}, table {tab.get(n) and hex(tab[n])}')
        print(f'name table / runtime defaults: {len(tab) - bad if bad < len(tab) else 0}/{len(tab)} identical')
        return 1 if bad else 0
    if not a.target:
        ap.error('target ELF missing')
    res = build(a.target, a.ref_elf, a.ref_funcs, names)
    syms = load_symbols(a.symbols) if a.symbols else {}
    serial = os.path.basename(a.target)
    # default: the existing profile (games/<family>/<ELF>.profile), else games/<--family>/<ELF>.profile
    known = [os.path.join(d, serial + '.profile') for d in glob.glob(os.path.join(ROOT, 'games', '*', ''))]
    known = [p for p in known if os.path.exists(p)]
    out = a.output or (known[0] if known else os.path.join(ROOT, 'games', a.family or '', serial + '.profile'))
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    lines = [f'# Address profile of {serial} (tools/port/profile.py, reference SCES_553.86; docs/NEW_GAME.md)',
             '# name,address; a missing name is 0 in the runtime and disables the feature that depends on it']
    unresolved, mismatch, checked = [], [], 0
    for name, a_fr, usage, _ in names:
        v, why = res[name]
        if name.startswith('rw.') and name[3:] in syms:
            checked += 1
            if v != syms[name[3:]]:
                mismatch.append(f'{name}: {v and hex(v)} != {syms[name[3:]]:#x} (rwsig)')
                v, why = None, 'differs from rwsig'
        if v is None:
            unresolved.append((name, usage, why)); lines.append(f'# non résolu : {name} ({usage}, {why})')
        else:
            lines.append(f'{name},0x{v:08x}')
        if a.report:
            print(f'{name:48} 0x{a_fr:08x} -> {"0x%08x" % v if v is not None else "-":10} {why}')
    open(out, 'w').write('\n'.join(lines) + '\n')
    req = [u for u in unresolved if u[1] == 'requis']
    print(f'{serial}: {len(names) - len(unresolved)}/{len(names)} names resolved -> {os.path.relpath(out)}'
          + (f'; {checked} compared with rwsig, {len(mismatch)} mismatches' if syms else ''))
    for m in mismatch:
        print('  mismatch', m)
    for n, u, why in unresolved:
        print(f'  unresolved ({u}): {n} - {why}')
    return 1 if req or mismatch else 0


if __name__ == '__main__':
    sys.exit(main())
