#!/usr/bin/env python3
"""
vudis.py — Minimal VU micro-mode disassembler (upper + lower pairs) for debugging VU1 microcode.

Input: a dump written by the runtime (PS2X_VU1_DUMP_ITOP): 16 KB code, 16 KB data, vf[32][4] floats, vi[16] ints,
then startPC, top, itop, codeSize — or a raw 16 KB code file with --raw.

Usage: python3 vudis.py DUMP [--from 0x0] [--to 0x400] [--raw]
"""
import argparse
import struct

DEST = lambda d: ''.join(c for c, b in zip('xyzw', (8, 4, 2, 1)) if d & b)
BC = 'xyzw'

UPPER_STD = {
    0x00: 'ADDbc', 0x01: 'ADDbc', 0x02: 'ADDbc', 0x03: 'ADDbc', 0x04: 'SUBbc', 0x05: 'SUBbc', 0x06: 'SUBbc',
    0x07: 'SUBbc', 0x08: 'MADDbc', 0x09: 'MADDbc', 0x0A: 'MADDbc', 0x0B: 'MADDbc', 0x0C: 'MSUBbc', 0x0D: 'MSUBbc',
    0x0E: 'MSUBbc', 0x0F: 'MSUBbc', 0x10: 'MAXbc', 0x11: 'MAXbc', 0x12: 'MAXbc', 0x13: 'MAXbc', 0x14: 'MINIbc',
    0x15: 'MINIbc', 0x16: 'MINIbc', 0x17: 'MINIbc', 0x18: 'MULbc', 0x19: 'MULbc', 0x1A: 'MULbc', 0x1B: 'MULbc',
    0x1C: 'MULq', 0x1D: 'MAXi', 0x1E: 'MULi', 0x1F: 'MINIi', 0x20: 'ADDq', 0x21: 'MADDq', 0x22: 'ADDi',
    0x23: 'MADDi', 0x24: 'SUBq', 0x25: 'MSUBq', 0x26: 'SUBi', 0x27: 'MSUBi', 0x28: 'ADD', 0x29: 'MADD',
    0x2A: 'MUL', 0x2B: 'MAX', 0x2C: 'SUB', 0x2D: 'MSUB', 0x2E: 'OPMSUB', 0x2F: 'MINI',
}
UPPER_SPEC = {  # (op11 >> 2) & 0x1F with low 2 bits = bc; full 11-bit codes
    0x00: 'ADDAbc', 0x01: 'SUBAbc', 0x02: 'MADDAbc', 0x03: 'MSUBAbc', 0x04: 'ITOF0', 0x05: 'FTOI0', 0x06: 'MULAbc',
    0x07: 'MULAq', 0x08: 'ADDAq', 0x09: 'SUBAq', 0x0A: 'ADDA', 0x0B: 'SUBA', 0x0C: 'MOVE', 0x0D: 'LQI', 0x0E: 'DIV',
    0x0F: 'MTIR',
}


def upper(w):
    op = w & 0x3F
    dest = (w >> 21) & 0xF
    ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    flags = ''.join(f for f, b in (('I', 31), ('E', 30), ('M', 29), ('D', 28), ('T', 27)) if w >> b & 1)
    d = DEST(dest)
    if op < 0x3C:
        name = UPPER_STD.get(op, f'u?{op:02x}')
        if name.endswith('bc'):
            name = name[:-2] + BC[op & 3]
            return f'{name}.{d} vf{fd}, vf{fs}, vf{ft}{BC[op & 3]}', flags
        if name in ('ADD', 'MADD', 'MUL', 'MAX', 'SUB', 'MSUB', 'OPMSUB', 'MINI'):
            return f'{name}.{d} vf{fd}, vf{fs}, vf{ft}', flags
        return f'{name}.{d} vf{fd}, vf{fs}', flags
    op11 = (w & 0x3) | (((w >> 6) & 0x1F) << 2)
    names = {0x7F: 'NOP' if w & 0x7FF == 0x2FF else None}
    hi = op11 >> 2
    bc = op11 & 3
    table = {0x00: 'ADDA', 0x01: 'SUBA', 0x02: 'MADDA', 0x03: 'MSUBA', 0x04: 'ITOF', 0x05: 'FTOI', 0x06: 'MULA',
             0x07: ('MULAq', 'ABS', 'MULAi', 'CLIP'), 0x08: ('ADDAq', 'MADDAq', 'ADDAi', 'MADDAi'),
             0x09: ('SUBAq', 'MSUBAq', 'SUBAi', 'MSUBAi'), 0x0A: ('ADDA', 'MADDA', 'MULA', '?'),
             0x0B: ('SUBA', 'MSUBA', 'OPMULA', 'NOP')}
    t = table.get(hi)
    if t is None:
        return f'u?spec{op11:03x}', flags
    if isinstance(t, tuple):
        n = t[bc]
        if n == 'NOP':
            return 'NOP', flags
        if n == 'CLIP':
            return f'CLIPw.{d} vf{fs}, vf{ft}', flags
        return f'{n}.{d} ACC, vf{fs}, vf{ft}', flags
    if t in ('ITOF', 'FTOI'):
        return f'{t}{[0, 4, 12, 15][bc]}.{d} vf{ft}, vf{fs}', flags
    return f'{t}{BC[bc]}.{d} ACC, vf{fs}, vf{ft}{BC[bc]}', flags


def simm11(w):
    v = w & 0x7FF
    return v - 0x800 if v & 0x400 else v


def lower(w, pc):
    op7 = w >> 25
    it, is_, id_ = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    ft, fs = it, is_
    dest = DEST((w >> 21) & 0xF)
    imm11 = simm11(w)
    imm15 = ((w >> 10) & 0x7800) | (w & 0x7FF)
    tgt = lambda: f'0x{(pc + 8 + imm11 * 8) & 0x3FFF:04x}'
    if op7 == 0x40:
        op6 = w & 0x3F
        if op6 < 0x3C:
            n = {0x30: 'IADD', 0x31: 'ISUB', 0x32: 'IADDI', 0x34: 'IAND', 0x35: 'IOR'}.get(op6)
            if n == 'IADDI':
                v = (w >> 6) & 0x1F
                v = v - 32 if v & 16 else v
                return f'IADDI vi{it}, vi{is_}, {v}'
            if n:
                return f'{n} vi{id_}, vi{is_}, vi{it}'
            return f'l?{op6:02x}'
        op11 = (w & 0x3) | (((w >> 6) & 0x1F) << 2)
        spec = {
            0x30: 'MOVE', 0x31: 'MR32', 0x34: 'LQI', 0x35: 'SQI', 0x36: 'LQD', 0x37: 'SQD', 0x38: 'DIV', 0x39: 'SQRT',
            0x3A: 'RSQRT', 0x3B: 'WAITQ', 0x3C: 'MTIR', 0x3D: 'MFIR', 0x3E: 'ILWR', 0x3F: 'ISWR', 0x40: 'RNEXT',
            0x41: 'RGET', 0x42: 'RINIT', 0x43: 'RXOR', 0x64: 'MFP', 0x68: 'XTOP', 0x69: 'XITOP', 0x6C: 'XGKICK',
            0x70: 'ESADD', 0x71: 'ERSADD', 0x72: 'ELENG', 0x73: 'ERLENG', 0x74: 'EATANxy', 0x75: 'EATANxz',
            0x76: 'ESUM', 0x78: 'ESQRT', 0x79: 'ERSQRT', 0x7A: 'ERCPR', 0x7B: 'WAITP', 0x7C: 'ESIN', 0x7D: 'EATAN',
            0x7E: 'EEXP',
        }.get(op11)
        if spec is None:
            return f'l?spec{op11:03x}'
        if spec in ('MOVE', 'MR32'):
            return f'{spec}.{dest} vf{ft}, vf{fs}'
        if spec in ('LQI', 'LQD'):
            return f'{spec}.{dest} vf{ft}, (vi{is_}{"++" if spec == "LQI" else "--"})'
        if spec in ('SQI', 'SQD'):
            return f'{spec}.{dest} vf{fs}, (vi{it}{"++" if spec == "SQI" else "--"})'
        if spec in ('ILWR', 'ISWR'):
            return f'{spec}.{dest} vi{it}, (vi{is_})'
        if spec == 'MTIR':
            return f'MTIR vi{it}, vf{fs}{BC[(w >> 21) & 3]}'
        if spec == 'MFIR':
            return f'MFIR.{dest} vf{ft}, vi{is_}'
        if spec in ('XTOP', 'XITOP'):
            return f'{spec} vi{it}'
        if spec == 'XGKICK':
            return f'XGKICK vi{is_}'
        if spec in ('DIV', 'RSQRT'):
            return f'{spec} Q, vf{fs}{BC[(w >> 21) & 3]}, vf{ft}{BC[(w >> 23) & 3]}'
        if spec == 'SQRT':
            return f'SQRT Q, vf{ft}{BC[(w >> 23) & 3]}'
        if spec == 'MFP':
            return f'MFP.{dest} vf{ft}, P'
        if spec in ('WAITQ', 'WAITP'):
            return spec
        return f'{spec} vf{fs}'
    n = {0x00: 'LQ', 0x01: 'SQ', 0x04: 'ILW', 0x05: 'ISW', 0x08: 'IADDIU', 0x09: 'ISUBIU', 0x10: 'FCEQ',
         0x11: 'FCSET', 0x12: 'FCAND', 0x13: 'FCOR', 0x14: 'FSEQ', 0x15: 'FSSET', 0x16: 'FSAND', 0x17: 'FSOR',
         0x18: 'FMEQ', 0x1A: 'FMAND', 0x1B: 'FMOR', 0x1C: 'FCGET', 0x20: 'B', 0x21: 'BAL', 0x24: 'JR', 0x25: 'JALR',
         0x28: 'IBEQ', 0x29: 'IBNE', 0x2C: 'IBLTZ', 0x2D: 'IBGTZ', 0x2E: 'IBLEZ', 0x2F: 'IBGEZ'}.get(op7)
    if n is None:
        return f'l?{op7:02x}'
    if n == 'LQ':
        return f'LQ.{dest} vf{ft}, {imm11}(vi{is_})'
    if n == 'SQ':
        return f'SQ.{dest} vf{fs}, {imm11}(vi{it})'
    if n in ('ILW', 'ISW'):
        return f'{n}.{dest} vi{it}, {imm11}(vi{is_})'
    if n in ('IADDIU', 'ISUBIU'):
        return f'{n} vi{it}, vi{is_}, {imm15}'
    if n == 'B':
        return f'B {tgt()}'
    if n == 'BAL':
        return f'BAL vi{it}, {tgt()}'
    if n == 'JR':
        return f'JR vi{is_}'
    if n == 'JALR':
        return f'JALR vi{it}, vi{is_}'
    if n in ('IBEQ', 'IBNE'):
        return f'{n} vi{it}, vi{is_}, {tgt()}'
    if n.startswith('IB'):
        return f'{n} vi{is_}, {tgt()}'
    if n == 'FCGET':
        return f'FCGET vi{it}'
    if n.startswith('FS') or n.startswith('FM') or n.startswith('FC'):
        return f'{n} vi{it}, {w & 0xFFFFFF:#x}' if n.startswith('FC') else f'{n} vi{it}, vi{is_}, {imm15:#x}'
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump')
    ap.add_argument('--from', dest='start', default='0')
    ap.add_argument('--to', dest='end', default='0x4000')
    ap.add_argument('--raw', action='store_true')
    a = ap.parse_args()
    data = open(a.dump, 'rb').read()
    code = data[:0x4000]
    for pc in range(int(a.start, 16), min(int(a.end, 16), 0x4000), 8):
        lo, up = struct.unpack_from('<II', code, pc)
        u, flags = upper(up)
        l = f'LOI {struct.unpack("<f", struct.pack("<I", lo))[0]:g}' if up >> 31 & 1 else lower(lo, pc)
        print(f'{pc:04x}: {up:08x} {lo:08x}  {flags:3} {u:34} {l}')


if __name__ == '__main__':
    main()
