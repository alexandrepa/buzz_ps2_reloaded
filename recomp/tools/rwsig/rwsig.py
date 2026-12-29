#!/usr/bin/env python3
"""Names the RenderWare functions (and variables) of the PS2 executable by matching them against the SDK libraries
(your own licensed SDK, not provided). Only names, addresses and sizes come out; no SDK code.

1. Signatures: code words of every function of the objects of the .a archives, relocated fields masked (R_MIPS_26: 26
   bits, HI16/LO16/GPREL16/...: 16 bits); kept if it appears exactly once in the code (>= --min-words words).
2. Link order: the functions of one .o are contiguous. The object base (address - offset, median of the placed
   functions) rejects false matches and settles ambiguous or too-short ones.
3. Call graph: in a verified function (code identical up to the mask), each relocation designates a symbol; the value
   read back from the executable (jal/j, lui+addiu pair, $gp) gives its address, even if its function changed in 3.7.
   Iterated to a fixed point; the variables found this way go to --data.
4. Order: the remaining functions of an object, between two placed functions, matched by rank with the game's.
Usage: rwsig.py ELF LIBDIR... [--min-words 6] [--functions port/functions.csv] [--data rw_data.csv] > rw_symbols.csv
Columns (names kept in French, they are read by other tools): adresse,nom,taille,bibliotheque,objet,preuve; the proof
is signature (unique code), objet (code identical at the place given by its object or by a reference), appel (address
given by a reference, different code: game size), ordre (same rank between two placed functions of its object,
neighbouring size).
With --functions, the function targeted by a reference must start a game function.
"""
import sys, struct, glob, os, subprocess, tempfile, collections, csv, bisect, difflib
from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection

R26, HI16, LO16, GPREL16 = 4, 5, 6, 7
TEXT_SLACK = 0x2000   # tolerated gap between a function and its object's base (functions changed in 3.7)
SINGLE_MIN_WORDS = 16
DATA_MIN_WORDS = 6     # distinct non-zero words of a data section required to search for it by content
DATA_MIN_RATIO = 0.85  # share of identical words (excluding pointers)
SIMILAR_MIN = 0.35     # minimum similarity of a name not verified by code (call from changed code, order)
ALIGN_MIN_RATIO = 0.6  # minimum similarity (difflib) of a changed function for reading its relocations

def opt(name, default=None):
    return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else default

def sext16(v):
    return v - 0x10000 if v & 0x8000 else v

class Game:
    def __init__(self, path):
        with open(path, 'rb') as f:
            e = ELFFile(f)
            loads = [s for s in e.iter_segments() if s['p_type'] == 'PT_LOAD']
            self.segs = [(s['p_vaddr'], s.data()[:s['p_filesz']]) for s in loads]
            seg = next(s for s in loads if s['p_flags'] & 1)
            data = seg.data()[:seg['p_filesz']]
            self.base = seg['p_vaddr']
            self.text = struct.unpack('<%dI' % (len(data) // 4), data[:len(data) // 4 * 4])
            ri = e.get_section_by_name('.reginfo')
            self.gp = struct.unpack('<6I', ri.data()[:24])[5] if ri else None
            tx = e.get_section_by_name('.text')   # a single loaded segment can hold code and data
            self.text_end = tx['sh_addr'] + tx['sh_size'] if tx else self.base + len(self.text) * 4
        self.index = collections.defaultdict(list)
        for i, w in enumerate(self.text):
            self.index[w].append(i)
        self.dwords = {}   # data (non-executable segments): address -> word, and word index
        self.dindex = collections.defaultdict(list)
        for va, d in self.segs:
            for i in range(len(d) // 4):
                a = va + 4 * i
                if self.base <= a < self.text_end:
                    continue
                w = struct.unpack_from('<I', d, 4 * i)[0]
                self.dwords[a] = w
                if w:
                    self.dindex[w].append(a)

    def word(self, addr):
        i = (addr - self.base) // 4
        return self.text[i] if 0 <= i < len(self.text) else None

    def mem32(self, addr):
        for va, d in self.segs:
            if va <= addr and addr + 4 <= va + len(d):
                return struct.unpack_from('<I', d, addr - va)[0]
        return None

    def matches(self, addr, fn):
        s = (addr - self.base) // 4
        if s < 0 or s + len(fn.words) > len(self.text):
            return False
        t = self.text
        return all((t[s + k] & m) == (w & m) for k, (w, m) in enumerate(zip(fn.words, fn.mask)))

    def dhits(self, words, mask, ptr_ok):
        """Most likely base of a data section among the game's: equal words outside pointers
        (>= DATA_MIN_RATIO), every relocated pointer valid (ptr_ok); None if absent or ambiguous."""
        anchors = sorted((len(self.dindex.get(w, ())), j) for j, (w, m) in enumerate(zip(words, mask)) if m and w)
        cands = set()
        for n, j in anchors[:6]:
            if n <= 64:
                cands.update(a - 4 * j for a in self.dindex.get(words[j], ()))
        fixed = [k for k, m in enumerate(mask) if m]
        scored = []
        for b in cands:
            if any(not ptr_ok(self.dwords.get(b + 4 * k)) for k, m in enumerate(mask) if not m):
                continue
            eq = sum(self.dwords.get(b + 4 * k) == words[k] for k in fixed)
            scored.append((eq / max(len(fixed), 1), b))
        scored.sort(reverse=True)
        if not scored or scored[0][0] < DATA_MIN_RATIO or (len(scored) > 1 and scored[1][0] >= DATA_MIN_RATIO):
            return None
        return scored[0][1]

    def hits(self, fn, limit=64):
        anchors = [(len(self.index.get(w, ())), j) for j, (w, m) in enumerate(zip(fn.words, fn.mask)) if m == 0xFFFFFFFF]
        if not anchors:
            return None
        _, j = min(anchors)
        out = []
        for p in self.index.get(fn.words[j], ()):
            a = self.base + (p - j) * 4
            if self.matches(a, fn):
                out.append(a)
                if len(out) > limit:
                    return None
        return out

class Func:
    __slots__ = ('name', 'off', 'words', 'mask', 'relocs', 'unit')

class Unit:
    """A .text section of an object: its functions keep their relative offsets in the executable."""
    def __init__(self, key, obj, sec):
        self.key, self.lib, self.obj, self.sec, self.funcs = key, os.path.basename(key[0]), obj, sec, []

def load_archive(archive, units, symdefs, datadef):
    lib = os.path.basename(archive)
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(['ar', 'x', os.path.abspath(archive)], cwd=tmp, check=True)
        for obj in sorted(os.listdir(tmp)):
            with open(os.path.join(tmp, obj), 'rb') as f:
                try:
                    e = ELFFile(f)
                except Exception:
                    continue
                symtab = e.get_section_by_name('.symtab')
                if not symtab:
                    continue
                secs = list(e.iter_sections())
                ri = e.get_section_by_name('.reginfo')
                gp0 = struct.unpack('<6i', ri.data()[:24])[5] if ri else 0   # gp of the object (local GPREL16 addend)
                syms = list(symtab.iter_symbols())
                # named symbols of the object by section: (offset, size, name, type)
                bysec = collections.defaultdict(list)
                for s in syms:
                    if s.name and isinstance(s['st_shndx'], int) and s['st_info']['type'] in ('STT_FUNC', 'STT_OBJECT', 'STT_NOTYPE'):
                        bysec[s['st_shndx']].append((s['st_value'], s['st_size'], s.name, s['st_info']['type']))
                key = (archive, obj)
                symdefs[key] = {si: sorted(v) for si, v in bysec.items()}
                symdefs[key]['names'] = {si: secs[si].name for si in range(len(secs))}
                for s in syms:   # global variables: object and section that define them
                    if s.name and isinstance(s['st_shndx'], int) and s['st_shndx'] and s['st_info']['bind'] == 'STB_GLOBAL' \
                            and not secs[s['st_shndx']].name.startswith('.text'):
                        datadef.setdefault(s.name, (key, s['st_shndx']))
                drel = symdefs[key]['drel'] = {}
                dsec = symdefs[key]['dsec'] = {}   # content of the data sections, pointers masked
                for si, sd in enumerate(secs):
                    if sd['sh_type'] == 'SHT_PROGBITS' and sd['sh_flags'] & 2 and not sd['sh_flags'] & 4 \
                            and not sd.name.startswith(('.mdebug', '.debug', '.reginfo')):   # SHF_ALLOC, pas SHF_EXECINSTR
                        raw = sd.data()
                        dsec[si] = list(struct.unpack('<%dI' % (len(raw) // 4), raw[:len(raw) // 4 * 4]))
                for rs in secs:   # pointers in the data (callback tables, node definitions)
                    if isinstance(rs, RelocationSection) and rs['sh_info'] and not secs[rs['sh_info']].name.startswith(('.text', '.mdebug', '.debug')):
                        sd = secs[rs['sh_info']]
                        raw = sd.data() if sd['sh_type'] != 'SHT_NOBITS' else b''
                        for r in rs.iter_relocations():
                            if r['r_info_type'] == 2 and r['r_offset'] + 4 <= len(raw):   # R_MIPS_32
                                sy = syms[r['r_info_sym']]
                                tgt = (sy['st_shndx'] if isinstance(sy['st_shndx'], int) else None,
                                       sy.name if sy['st_info']['type'] != 'STT_SECTION' else None)
                                drel.setdefault(rs['sh_info'], []).append(
                                    (r['r_offset'], tgt, struct.unpack_from('<I', raw, r['r_offset'])[0]))
                for si, sec in enumerate(secs):
                    if sec.name != '.text' and not sec.name.startswith('.text.'):
                        continue
                    code = sec.data()
                    words = list(struct.unpack('<%dI' % (len(code) // 4), code[:len(code) // 4 * 4]))
                    mask = [0xFFFFFFFF] * len(words)
                    rels = []  # (word index, type, symbol, addend read from the object)
                    for rs in secs:
                        if isinstance(rs, RelocationSection) and rs['sh_info'] == si:
                            for r in rs.iter_relocations():
                                i, t = r['r_offset'] // 4, r['r_info_type']
                                if i < len(mask):
                                    mask[i] &= 0xFC000000 if t == R26 else 0xFFFF0000
                                    rels.append((i, t, r['r_info_sym']))
                    u = Unit(key, obj, si)
                    fsyms = sorted((s['st_value'], s['st_size'], s.name) for s in syms
                                   if s['st_info']['type'] == 'STT_FUNC' and s['st_shndx'] == si)
                    for k, (off, size, name) in enumerate(fsyms):
                        if not size:
                            size = (fsyms[k + 1][0] if k + 1 < len(fsyms) else len(code)) - off
                        a, b = off // 4, (off + size) // 4
                        fn = Func()
                        fn.name, fn.off, fn.words, fn.mask, fn.unit = name, off, words[a:b], mask[a:b], u
                        fn.relocs = []
                        hi = {}
                        for i, t, symi in sorted(rels):
                            if not a <= i < b:
                                continue
                            s = syms[symi]
                            tgt = (s['st_shndx'] if isinstance(s['st_shndx'], int) else None,
                                   s.name if s['st_info']['type'] != 'STT_SECTION' else None)
                            w = words[i]
                            if t == R26:
                                fn.relocs.append((i - a, t, tgt, (w & 0x3FFFFFF) << 2, None))
                            elif t == HI16:
                                hi[symi] = i - a
                            elif t == LO16 and symi in hi:
                                h = hi[symi]
                                fn.relocs.append((i - a, t, tgt, ((words[a + h] & 0xFFFF) << 16) + sext16(w & 0xFFFF), h))
                            elif t == GPREL16:
                                local = s['st_info']['bind'] == 'STB_LOCAL'   # ABI: gp0 for local symbols only
                                fn.relocs.append((i - a, t, tgt, sext16(w & 0xFFFF) + (gp0 if local else 0), None))
                        u.funcs.append(fn)
                    if u.funcs:
                        units.append(u)

def main():
    args = []
    skip = False
    for a in sys.argv[1:]:
        if skip:
            skip = False; continue
        if a.startswith('--'):
            skip = True; continue
        args.append(a)
    minw = int(opt('--min-words', 6))
    game = Game(args[0])
    units, symdefs, datadef = [], {}, {}
    for libdir in args[1:]:
        for archive in sorted(glob.glob(os.path.join(libdir, '*.a'))):
            load_archive(archive, units, symdefs, datadef)
    fbounds, fstarts = {}, []   # all starts (entry_ included); starts of real functions (FUN_, thunk_)
    fpath = opt('--functions')
    if fpath and os.path.exists(fpath):
        for r in csv.DictReader(open(fpath)):
            fbounds[int(r['Start'], 16)] = int(r['Size'])
            if r['Name'].startswith(('FUN_', 'thunk_')):
                fstarts.append(int(r['Start'], 16))
    fstarts.sort()

    placed = {}    # name -> (address, size, Unit or None, proof, Func or None)
    at = {}        # address -> name
    data = {}      # name -> (address, size, lib, object)
    first = {}     # the first SDK (3.5) wins: name -> Unit
    for u in units:
        for fn in u.funcs:
            first.setdefault(fn.name, []).append(fn)
    unit_of = {(u.key, u.sec): u for u in units}

    def place(fn, addr, proof):
        if fn.name in placed or addr in at:
            return False
        placed[fn.name] = (addr, len(fn.words) * 4, fn.unit, proof, fn)
        at[addr] = fn.name
        return True

    # 1. signatures uniques
    allhits = {}
    unique = collections.defaultdict(list)   # address -> functions; several names = identical code, left to step 2
    for u in units:
        for fn in u.funcs:
            if len(fn.words) < 2:
                continue
            h = game.hits(fn)
            allhits[id(fn)] = h
            if h and len(h) == 1 and len(fn.words) >= minw:
                unique[h[0]].append(fn)
    for a, fns in sorted(unique.items()):
        if len({f.name for f in fns}) == 1:
            place(fns[0], a, 'signature')
    # 2. object bases: drop isolated placements far from the base, settle ambiguous and short ones
    def unit_base(u):
        b = sorted(placed[f.name][0] - f.off for f in u.funcs if f.name in placed and placed[f.name][2] is u)
        return b[len(b) // 2] if b else None
    for u in units:
        b = unit_base(u)
        mine = [f for f in u.funcs if f.name in placed and placed[f.name][2] is u]
        if b is None or len(mine) < 2:
            continue
        for f in mine:
            if abs(placed[f.name][0] - f.off - b) > TEXT_SLACK:
                del at[placed[f.name][0]]; del placed[f.name]
    for u in units:   # alone in its object and short: probably a coincidence in the game's code
        mine = [f for f in u.funcs if f.name in placed and placed[f.name][2] is u]
        if len(mine) == 1 and len(mine[0].words) < SINGLE_MIN_WORDS:
            del at[placed[mine[0].name][0]]; del placed[mine[0].name]
    for _ in range(3):
        for u in units:
            b = unit_base(u)
            if b is None:
                continue
            for f in u.funcs:
                if f.name in placed:
                    continue
                exp = b + f.off
                if game.matches(exp, f):
                    place(f, exp, 'objet')
                    continue
                h = allhits.get(id(f))
                if h:
                    near = [a for a in h if abs(a - exp) <= TEXT_SLACK]
                    if len(near) == 1:
                        place(f, near[0], 'objet')
    # 3. call graph and references from verified functions, then from the data (callback tables)
    def resolve(key, tgt, addend):
        """(name, [Func], is_code, offset in the symbol) of the symbol targeted by a relocation of object key."""
        shndx, name = tgt
        defs = symdefs[key]
        if name:
            return name, first.get(name, []), None, 0
        if shndx is None or shndx not in defs:
            return None, None, None, 0
        secname = defs['names'].get(shndx, '')
        is_text = secname.startswith('.text')
        cand = [d for d in defs[shndx] if (d[0] <= addend < d[0] + max(d[1], 1) or d[0] == addend)
                and (not is_text or d[3] == 'STT_FUNC')]   # not the labels (gcc2_compiled., __gnu_compiled_c)
        if not cand:
            return None, None, None, 0
        off, size, nm, typ = cand[0]
        if not is_text:
            return nm, [], False, addend - off
        if addend != off:      # label or internal jump, not a function
            return None, None, None, 0
        u2 = unit_of.get((key, shndx))
        return nm, [f for f in (u2.funcs if u2 else ()) if f.off == off], True, 0
    text_end = game.text_end
    def norm(w):
        op = w >> 26
        return w & 0xFC000000 if op in (2, 3) else (w & 0xFFFF0000 if op >= 4 else w)
    def aligned(fn, addr, size):
        """Changed code: rank of each SDK word in the game function (identical blocks from difflib), or None."""
        n = min(max(size // 4, 1), len(fn.words) * 4)
        g = [norm(game.word(addr + 4 * i) or 0) for i in range(n)]
        sm = difflib.SequenceMatcher(None, [norm(w) for w in fn.words], g, autojunk=False)
        if sm.ratio() < ALIGN_MIN_RATIO:
            return None
        pos = {}
        for a, b, ln in sm.get_matching_blocks():
            if ln >= 3:
                pos.update((a + d, b + d) for d in range(ln))
        return pos
    secbase = {}       # (object, data section) -> address in the executable
    weak = []          # (name, [Func], address) taken from data, less reliable than those taken from code
    def gsize(a):
        i = bisect.bisect_right(fstarts, a)
        return fstarts[i] - a if fstarts and i < len(fstarts) else fbounds.get(a, 0)
    def apply_weak():
        names = collections.defaultdict(set)
        for nm, tfn, a in weak:
            names[a].add(nm)
        for nm, tfn, a in weak:
            if len(names[a]) > 1:   # two different callbacks read at the same address: ambiguous
                continue
            sz = len(tfn[0].words) * 4
            if nm not in placed and a not in at and abs(gsize(a) - sz) <= max(64, sz // 10):
                on_code(nm, tfn, a, check=True)
        weak.clear()
    dwork = []
    def similar(fn, a):
        """Similarity (difflib, normalised instructions) between an SDK function and the game function at a."""
        n = min(max(gsize(a) // 4, 1), 4 * len(fn.words))
        g = [norm(game.word(a + 4 * i) or 0) for i in range(n)]
        return difflib.SequenceMatcher(None, [norm(w) for w in fn.words], g, autojunk=False).ratio()
    def on_code(nm, tfn, sym_addr, strong=True, check=False):
        if nm in placed or sym_addr in at:
            return
        ok = [f for f in tfn if game.matches(sym_addr, f)]
        if ok:
            place(ok[0], sym_addr, 'objet')
            work.append(nm)
            return
        if not strong:   # pointer read in a data structure: applied after the code's fixed point
            weak.append((nm, tfn, sym_addr))
            return
        if check and similar(tfn[0], sym_addr) < SIMILAR_MIN:   # reference read in code that itself changed
            return
        if sym_addr in fbounds or (not fbounds and game.base <= sym_addr < text_end):
            sz = fbounds.get(sym_addr, len(tfn[0].words) * 4)  # size of the game function
            placed[nm] = (sym_addr, sz, tfn[0].unit, 'appel', tfn[0])
            at[sym_addr] = nm
            work.append(nm)
    def on_section(key, tgt, val, addend):
        """Reference relative to a data section (static variables, often without a symbol): base of the section."""
        dk = (key, tgt[0])
        if tgt[1] is None and tgt[0] is not None and dk not in secbase and tgt[0] in symdefs[key]['names'] \
                and not symdefs[key]['names'][tgt[0]].startswith('.text'):
            b = (val - addend) & 0xFFFFFFFF
            if not game.base <= b < text_end:
                secbase[dk] = b
                dwork.append(dk)
    def on_data(key, tgt, nm, sym_addr, strong=True):
        if game.base <= sym_addr < text_end or nm in placed or not sym_addr:
            return
        dk = (key, tgt[0]) if tgt[1] is None else datadef.get(nm)   # object and section that define the variable
        if dk and dk[0] in symdefs:
            d = [x for x in symdefs[dk[0]].get(dk[1], ()) if x[2] == nm]
            if d and dk not in secbase:
                secbase[dk] = sym_addr - d[0][0]
                dwork.append(dk)
        if nm not in data or (strong and not data[nm][4]):
            d = [x for x in symdefs[dk[0]].get(dk[1], ()) if x[2] == nm] if dk else []
            lib, obj = (os.path.basename(dk[0][0]), dk[0][1]) if dk else ('?', '?')
            data[nm] = (sym_addr, d[0][1] if d else 0, lib, obj, strong)
    work = [n for n in placed]
    seen = set()
    def propagate():
        while work or dwork:
            while dwork:   # pointers (R_MIPS_32) of a data section whose base is known
                key, si = dwork.pop()
                base = secbase[(key, si)]
                for off, tgt, addend in symdefs[key].get('drel', {}).get(si, ()):
                    val = game.mem32(base + off)
                    if not val:
                        continue
                    on_section(key, tgt, val, addend)
                    nm, tfn, is_code, inner = resolve(key, tgt, addend)
                    if not nm:
                        continue
                    sym_addr = (val - addend if tgt[1] else val - inner) & 0xFFFFFFFF
                    if tfn:
                        on_code(nm, tfn, sym_addr, strong=False)
                    elif not is_code:
                        on_data(key, tgt, nm, sym_addr, strong=False)
            if not work:
                break
            name = work.pop()
            if name in seen:
                continue
            seen.add(name)
            addr, size, u, proof, fn = placed[name]
            if fn is None:
                continue
            pos = aligned(fn, addr, size) if proof in ('appel', 'ordre') else None
            if pos is None and proof in ('appel', 'ordre'):
                continue
            for k, t, tgt, addend, hk in fn.relocs:
                if pos is not None:   # changed code: position of the relocation in the game function
                    if k not in pos or (hk is not None and hk not in pos):
                        continue
                    k, hk = pos[k], (pos[hk] if hk is not None else None)
                    if (t == R26 and game.word(addr + k * 4) >> 26 not in (2, 3)) or \
                            (hk is not None and game.word(addr + hk * 4) >> 26 != 0x0F):   # jal/j, lui
                        continue
                pc = addr + k * 4
                w = game.word(pc)
                if t == R26:
                    val = ((pc + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
                    a_obj = addend if tgt[1] is None else 0
                elif t == LO16:
                    val = ((game.word(addr + hk * 4) & 0xFFFF) << 16) + sext16(w & 0xFFFF)
                    a_obj = addend
                else:
                    if game.gp is None:
                        continue
                    val = game.gp + sext16(w & 0xFFFF)
                    a_obj = addend
                if t != R26:
                    on_section(u.key, tgt, val, a_obj)
                nm, tfn, is_code, inner = resolve(u.key, tgt, a_obj)
                if not nm:
                    continue
                sym_addr = ((val - a_obj) if tgt[1] else val - inner) & 0xFFFFFFFF
                if tfn and t in (R26, LO16):
                    on_code(nm, tfn, sym_addr, check=pos is not None)
                elif not tfn and t != R26 and not is_code:
                    on_data(u.key, tgt, nm, sym_addr)

        return len(placed)
    def by_order():
        # 4. order: between two placed functions of one object, as many game functions (FUN_) as remaining SDK functions
        #    -> matched in order (functions changed in 3.7 with no reference from verified code)
        if fstarts:
            for u in units:
                fs = sorted(u.funcs, key=lambda f: f.off)
                anchors = [k for k, f in enumerate(fs) if f.name in placed and placed[f.name][2] is u]
                for i, j in zip(anchors, anchors[1:]):
                    mid = fs[i + 1:j]
                    if not mid or any(f.name in placed for f in mid):
                        continue
                    a0, a1 = placed[fs[i].name][0], placed[fs[j].name][0]
                    g = [a for a in fstarts[bisect.bisect_right(fstarts, a0):bisect.bisect_left(fstarts, a1)] if a not in at]
                    if len(g) != len(mid):
                        continue
                    ends = g[1:] + [a1]
                    sizes = [e - a for a, e in zip(g, ends)]
                    if all(abs(sz - len(f.words) * 4) <= max(64, len(f.words) * 2) and similar(f, a) >= SIMILAR_MIN
                           for a, sz, f in zip(g, sizes, mid)):
                        for a, sz, f in zip(g, sizes, mid):
                            placed[f.name] = (a, sz, u, 'ordre', f)
                            at[a] = f.name
                            work.append(f.name)

        return len(placed)
    # 3b. data sections recognised by content (pointers masked): base known without a reference from the code
    found = []
    for key, defs in symdefs.items():
        for si, words in defs['dsec'].items():
            if (key, si) in secbase:
                continue
            masked = {off // 4 for off, _, _ in defs['drel'].get(si, ())}
            mask = [0 if k in masked else 0xFFFFFFFF for k in range(len(words))]
            distinct = {w for w, m in zip(words, mask) if m and w}
            if len(distinct) < DATA_MIN_WORDS:
                continue
            h = game.dhits(words, mask, lambda v: v is not None and (v == 0 or v >= game.base))
            if h is not None:
                found.append((h, h + 4 * len(words), (key, si)))
    found.sort()   # two sections at the same place: content too trivial, neither is kept
    for k, (b, e, dk) in enumerate(found):
        if (k and found[k - 1][1] > b) or (k + 1 < len(found) and found[k + 1][0] < e):
            continue
        secbase[dk] = b
        dwork.append(dk)
    n = -1
    while n != len(placed):
        n = len(placed)
        propagate()
        apply_weak()
        propagate()
        by_order()

    print('adresse,nom,taille,bibliotheque,objet,preuve')
    for name, (addr, size, u, proof, fn) in sorted(placed.items(), key=lambda kv: kv[1][0]):
        print('0x%08x,%s,%d,%s,%s,%s' % (addr, name, size, u.lib, u.obj, proof))
    dpath = opt('--data')
    if dpath:
        with open(dpath, 'w') as f:
            f.write('adresse,nom,taille,bibliotheque,objet\n')
            byaddr = collections.defaultdict(list)
            for name, v in data.items():
                byaddr[v[0]].append((name, v))
            keep = []
            for addr, vs in byaddr.items():   # several names at one address: those taken from code, if alone
                strong = [x for x in vs if x[1][4]]
                if len(vs) == 1 or len(strong) == 1:
                    keep.append((strong or vs)[0])
            for name, (addr, size, lib, obj, _) in sorted(keep, key=lambda kv: kv[1][0]):
                f.write('0x%08x,%s,%d,%s,%s\n' % (addr, name, size, lib, obj))
    c = collections.Counter(p[3] for p in placed.values())
    total = sum(1 for n, f in first.items() if len(f[0].words) >= 2)
    print('# %d SDK functions, %d named (%s), %d variables' %
          (total, len(placed), ', '.join('%s %d' % kv for kv in c.most_common()), len(data)), file=sys.stderr)

main()
