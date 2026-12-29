#!/usr/bin/env python3
"""
elf_script_bindings.py — List every native function the ELF exposes to the Lua scripts.

Static scan of SCES_553.86: for each `jal` we rebuild the a0..a3 values set by the preceding
lui/addiu/ori/move instructions (same basic block, up to 12 instructions back, including the delay
slot). A call whose a1 points to an identifier string and a2 into the text segment is a candidate
"register(ctx, name, handler)". Call targets with many such calls are the registration helpers
(FUN_002ab7a8 = global function; others register into tables such as Video, Wait, Asset...).

Usage: python3 elf_script_bindings.py SCES_553.86 [--tsv out.tsv]
"""
import argparse
import collections
import re
import struct
import sys


def load_elf(path):
    data = open(path, 'rb').read()
    e_phoff, = struct.unpack_from('<I', data, 0x1C)
    e_phentsize, e_phnum = struct.unpack_from('<HH', data, 0x2A)
    segs = []
    for i in range(e_phnum):
        p_type, p_off, p_vaddr, _, p_filesz, _, p_flags, _ = struct.unpack_from('<8I', data, e_phoff + i * e_phentsize)
        if p_type == 1 and p_filesz:
            segs.append((p_vaddr, p_off, p_filesz, p_flags))
    return data, segs


class Mem:
    def __init__(self, data, segs):
        self.data, self.segs = data, segs

    def off(self, addr):
        for va, off, size, _ in self.segs:
            if va <= addr < va + size:
                return off + addr - va
        return None

    def is_text(self, addr):
        return any(va <= addr < va + size and flags & 1 for va, _, size, flags in self.segs)

    def cstr(self, addr, maxlen=80):
        o = self.off(addr)
        if o is None:
            return None
        end = self.data.find(b'\0', o, o + maxlen)
        if end < 0:
            return None
        try:
            return self.data[o:end].decode('ascii')
        except UnicodeDecodeError:
            return None


IDENT = re.compile(r'^[A-Za-z_][A-Za-z0-9_]{1,63}$')


def scan(mem):
    calls = collections.defaultdict(list)     # target -> [(site, a0, a1, a2)]
    for va, off, size, flags in mem.segs:
        if not flags & 1:
            continue
        words = struct.unpack_from(f'<{size // 4}I', mem.data, off)
        for i, w in enumerate(words):
            if w >> 26 != 3:              # jal
                continue
            target = ((va + i * 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
            regs = {}
            # instructions before the jal (oldest first) + the delay slot
            window = list(range(max(0, i - 12), i)) + [i + 1]
            for j in window:
                if j >= len(words):
                    continue
                x = words[j]
                op, rs, rt, imm = x >> 26, (x >> 21) & 31, (x >> 16) & 31, x & 0xFFFF
                simm = imm - 0x10000 if imm & 0x8000 else imm
                if op == 0x0F:                                    # lui
                    regs[rt] = imm << 16
                elif op == 0x09 and rs in regs:                   # addiu
                    regs[rt] = (regs[rs] + simm) & 0xFFFFFFFF
                elif op == 0x0D and rs in regs:                   # ori
                    regs[rt] = regs[rs] | imm
                elif op == 0 and (x & 0x3F) in (0x25, 0x2D) and rt == 0 and rs in regs:   # move (or/daddu rd,rs,zero)
                    regs[(x >> 11) & 31] = regs[rs]
                elif op in (0x09, 0x0F, 0x0D) or (op == 0 and (x & 0x3F) in (0x25, 0x2D, 0x21)):
                    regs.pop(rt if op else (x >> 11) & 31, None)
            calls[target].append((va + i * 4, regs.get(4), regs.get(5), regs.get(6)))
    return calls


def reg_arrays(mem, calls):
    """luaL_Reg arrays {name, function}... {0, 0} and the table they are registered into
    (a call whose a1 is the table name string and a2 the array)."""
    by_a2 = {}
    for target, sites in calls.items():
        for site, a0, a1, a2 in sites:
            if a2:
                by_a2.setdefault(a2, []).append((a1, target))
    out = []
    for va, off, size, flags in mem.segs:
        words = struct.unpack_from(f'<{size // 4}I', mem.data, off)
        i = 0
        while i < len(words) - 1:
            run, j = [], i
            while j < len(words) - 1:
                n = mem.cstr(words[j]) if words[j] else None
                if n and IDENT.match(n) and mem.is_text(words[j + 1]) and words[j + 1] % 4 == 0:
                    run.append((n, words[j + 1]))
                    j += 2
                else:
                    break
            if len(run) >= 2 and j < len(words) - 1 and words[j] == 0:
                start = va + i * 4
                table = None
                for a1, target in by_a2.get(start, []):
                    t = mem.cstr(a1) if a1 else None
                    if t and IDENT.match(t):
                        table = t
                out.append((start, table, run))
                i = j
            else:
                i += 1
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('elf')
    ap.add_argument('--tsv')
    ap.add_argument('--min', type=int, default=4, help='min registrations for a helper to be listed')
    a = ap.parse_args()
    mem = Mem(*load_elf(a.elf))
    calls = scan(mem)
    helpers = {}
    for target, sites in calls.items():
        regs = []
        for site, a0, a1, a2 in sites:
            name = mem.cstr(a1) if a1 else None
            if name and IDENT.match(name) and a2 and mem.is_text(a2):
                regs.append((site, name, a2, a0))
        if len(regs) >= a.min:
            helpers[target] = regs
    rows = []
    for target, regs in sorted(helpers.items(), key=lambda kv: -len(kv[1])):
        print(f'helper 0x{target:08x}: {len(regs)} registrations, e.g. {", ".join(r[1] for r in regs[:6])}')
        for site, name, handler, a0 in regs:
            rows.append((name, handler, target, site))
    for start, table, run in reg_arrays(mem, calls):
        print(f'luaL_Reg 0x{start:08x} table {table}: {len(run)} functions, e.g. {", ".join(n for n, _ in run[:5])}')
        for name, handler in run:
            rows.append((f'{table}.{name}' if table else f'?.{name}', handler, start, start))
    print(f'{len(rows)} registrations, {len({r[0] for r in rows})} distinct names')
    if a.tsv:
        with open(a.tsv, 'w') as fh:
            fh.write('name\thandler\thelper\tcall_site\n')
            for name, handler, target, site in sorted(rows):
                fh.write(f'{name}\t0x{handler:08x}\t0x{target:08x}\t0x{site:08x}\n')


if __name__ == '__main__':
    main()
