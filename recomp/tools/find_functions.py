#!/usr/bin/env python3
"""
find_functions.py — Add the function entries Ghidra missed to the PS2Recomp function map.

A recompiled game crashes on `guest-branch:missing-target` when an indirect call (vtable, callback table, Lua native
registration...) lands on an address that is not a known function start. Candidates:
  * 32-bit words of .data/.rodata/.sdata pointing into .text (vtables, luaL_Reg arrays, callbacks),
  * targets of JAL instructions,
  * lui/addiu or lui/ori pairs building a .text address in code,
and a candidate only counts if it sits on a function boundary: right after `jr $ra` + its delay slot (or a tail-call
`j` + delay slot), optionally followed by nop padding; or it starts with a stack-frame prologue (`addiu $sp,$sp,-N`);
or it is a data pointer within 4 words of another code pointer (vtable, callback or RenderWare plugin table); or it is
already the start of a known function.
New entries are inserted in functions.csv (End = the next known start).

Usage: python3 find_functions.py ELF functions.csv [--all-boundaries] [--extra 0x3a45f8,...]
"""
import argparse
import csv
import struct


def load_sections(path):
    data = open(path, 'rb').read()
    shoff, = struct.unpack_from('<I', data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x2E)
    secs = []
    for i in range(shnum):
        name, typ, flags, addr, off, size = struct.unpack_from('<IIIIII', data, shoff + i * shentsize)
        secs.append([name, typ, flags, addr, off, size])
    stroff = secs[shstrndx][4]
    out = {}
    for name, typ, flags, addr, off, size in secs:
        n = data[stroff + name:data.index(b'\0', stroff + name)].decode()
        out[n] = (addr, off, size, typ)
    return data, out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('elf')
    ap.add_argument('csv')
    ap.add_argument('--extra', default='', help='comma-separated addresses to force')
    ap.add_argument('--all-boundaries', action='store_true',
                    help='also add every position after jr $ra (vtables built at run time are invisible statically)')
    a = ap.parse_args()
    data, secs = load_sections(a.elf)
    taddr, toff, tsize, _ = secs['.text']
    tend = taddr + tsize

    def word(addr):
        return struct.unpack_from('<I', data, toff + addr - taddr)[0] if taddr <= addr < tend else None

    rows = list(csv.DictReader(open(a.csv)))
    starts = {int(r['Start'], 16) for r in rows}

    def on_boundary(addr):
        if addr in starts:
            return True
        w0 = word(addr)                                # addiu $sp,$sp,-N: a stack-frame prologue
        if w0 is not None and w0 >> 16 == 0x27BD and w0 & 0x8000:
            return True
        b = word(addr - 8)                             # branch right before (delay slot may be a nop)
        if b is not None and (b == 0x03E00008 or b >> 26 == 2):
            return True
        k = addr - 4
        while k >= taddr and word(k) == 0:            # nop padding
            k -= 4
        prev2, prev1 = word(k - 4), word(k)            # branch + delay slot
        if prev2 is None:
            return False
        jr_ra = prev2 == 0x03E00008
        j = prev2 >> 26 == 2
        return jr_ra or j

    cands = set()
    table_entries = set()          # code pointers within 4 words of another one: vtables, callback / plugin tables
    for name in ('.data', '.rodata', '.sdata', '.lit4', '.gcc_except_table'):
        if name not in secs or secs[name][3] == 8:      # NOBITS
            continue
        addr, off, size, _ = secs[name]
        vals = [struct.unpack_from('<I', data, off + i)[0] for i in range(0, size - 3, 4)]
        is_code = [taddr <= v < tend and v % 4 == 0 for v in vals]
        for i, v in enumerate(vals):
            if is_code[i]:
                cands.add(v)
                if any(is_code[j] for j in range(max(0, i - 4), min(len(vals), i + 5)) if j != i):
                    table_entries.add(v)
    regs = {}
    for i in range(tsize // 4):
        w = struct.unpack_from('<I', data, toff + i * 4)[0]
        op = w >> 26
        if op == 3:
            cands.add(((taddr + i * 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2))
        elif op == 0x0F:
            regs[(w >> 16) & 31] = (w & 0xFFFF) << 16
        elif op in (0x09, 0x0D) and ((w >> 21) & 31) in regs:
            imm = w & 0xFFFF
            v = regs[(w >> 21) & 31] + (imm - 0x10000 if op == 0x09 and imm & 0x8000 else imm)
            if op == 0x0D:
                v = regs[(w >> 21) & 31] | imm
            if taddr <= v < tend:
                cands.add(v & 0xFFFFFFFF)
    if a.all_boundaries:            # every position right after `jr $ra` + delay slot (+ nop padding)
        for i in range(tsize // 4 - 2):
            if struct.unpack_from('<I', data, toff + i * 4)[0] == 0x03E00008:
                k = taddr + (i + 2) * 4
                while k < tend and word(k) == 0:
                    k += 4
                cands.add(k)
    for x in filter(None, a.extra.split(',')):
        cands.add(int(x, 16))
    new = sorted(c for c in cands if c % 4 == 0 and c not in starts and (on_boundary(c) or c in table_entries))
    forced = {int(x, 16) for x in filter(None, a.extra.split(','))}
    new = sorted(set(new) | (forced - starts))
    allstarts = sorted(starts | set(new))
    nxt = {s: (allstarts[i + 1] if i + 1 < len(allstarts) else tend) for i, s in enumerate(allstarts)}
    for s in new:
        rows.append({'Name': f'fn_{s:08x}', 'Start': f'0x{s:08X}', 'End': f'0x{nxt[s]:08X}', 'Size': str(nxt[s] - s)})
    rows.sort(key=lambda r: int(r['Start'], 16))
    with open(a.csv, 'w', newline='') as fh:
        w = csv.DictWriter(fh, fieldnames=['Name', 'Start', 'End', 'Size'])
        w.writeheader()
        w.writerows(rows)
    print(f'{len(cands)} candidates, {len(new)} new function entries added (e.g. {", ".join(hex(x) for x in new[:8])})')


if __name__ == '__main__':
    main()
