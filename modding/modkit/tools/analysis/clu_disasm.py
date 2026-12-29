#!/usr/bin/env python3
"""
clu_disasm.py — Disassembler for Buzz! PS2 Lua scripts (SCRIPTS.PAK/*.clu).

The .clu files are Lua 5.1 bytecode ("\\x1bLuaQ", format 0, little endian, int/size_t/
instruction = 4 bytes) with **4-byte float** lua_Number (header byte 11 = 4, integral = 0).
Prints every function prototype: constants and instructions with resolved constants, and
optionally a compact "call trace" (--calls) that shows each global call with its constant
arguments — enough to read data-building scripts such as RoundSetup.clu.

Usage:
  python3 clu_disasm.py FILE.clu [--calls]
  python3 clu_disasm.py --pak SCRIPTS.PAK Scripts/RoundSetup.clu [--calls]
  python3 clu_disasm.py --pak SCRIPTS.PAK Scripts/GameSetup.clu --emit-lua > GameSetup.lua
"""
import argparse
import re
import struct
import sys
import zipfile

OPS = ['MOVE', 'LOADK', 'LOADBOOL', 'LOADNIL', 'GETUPVAL', 'GETGLOBAL', 'GETTABLE', 'SETGLOBAL',
       'SETUPVAL', 'SETTABLE', 'NEWTABLE', 'SELF', 'ADD', 'SUB', 'MUL', 'DIV', 'MOD', 'POW', 'UNM',
       'NOT', 'LEN', 'CONCAT', 'JMP', 'EQ', 'LT', 'LE', 'TEST', 'TESTSET', 'CALL', 'TAILCALL',
       'RETURN', 'FORLOOP', 'FORPREP', 'TFORLOOP', 'SETLIST', 'CLOSE', 'CLOSURE', 'VARARG']


class Reader:
    def __init__(self, data):
        self.d, self.p = data, 0

    def take(self, n):
        b = self.d[self.p:self.p + n]
        self.p += n
        return b

    def u8(self):
        return self.take(1)[0]

    def i32(self):
        return struct.unpack('<i', self.take(4))[0]

    def string(self):
        n = struct.unpack('<I', self.take(4))[0]
        return self.take(n)[:-1].decode('latin1') if n else None


class Proto:
    pass


def read_function(r):
    f = Proto()
    f.source = r.string()
    f.line, f.lastline = r.i32(), r.i32()
    f.nups, f.nparams, f.vararg, f.maxstack = r.u8(), r.u8(), r.u8(), r.u8()
    f.code = [struct.unpack('<I', r.take(4))[0] for _ in range(r.i32())]
    f.consts = []
    for _ in range(r.i32()):
        t = r.u8()
        if t == 0:
            f.consts.append(None)
        elif t == 1:
            f.consts.append(bool(r.u8()))
        elif t == 3:
            v = struct.unpack('<f', r.take(4))[0]
            f.consts.append(int(v) if v == int(v) else v)
        elif t == 4:
            f.consts.append(r.string())
        else:
            raise ValueError(f'constant type {t}')
    f.protos = [read_function(r) for _ in range(r.i32())]
    f.lineinfo = [r.i32() for _ in range(r.i32())]
    f.locvars = [(r.string(), r.i32(), r.i32()) for _ in range(r.i32())]
    f.upvals = [r.string() for _ in range(r.i32())]
    return f


def load(data):
    if data[:5] != b'\x1bLuaQ':
        raise ValueError('not Lua 5.1 bytecode')
    hdr = data[5:12]
    if hdr != b'\x00\x01\x04\x04\x04\x04\x00':
        raise ValueError(f'unexpected header {hdr.hex()}')
    return read_function(Reader(data[12:]))


# ----------------------------------------------------------------------------- writer

def _w_string(s):
    if s is None:
        return struct.pack('<I', 0)
    b = s.encode('latin1') + b'\0'
    return struct.pack('<I', len(b)) + b


def write_function(f):
    out = bytearray(_w_string(f.source))
    out += struct.pack('<ii', f.line, f.lastline)
    out += bytes([f.nups, f.nparams, f.vararg, f.maxstack])
    out += struct.pack('<i', len(f.code)) + b''.join(struct.pack('<I', i) for i in f.code)
    out += struct.pack('<i', len(f.consts))
    for c in f.consts:
        if c is None:
            out += b'\0'
        elif isinstance(c, bool):
            out += bytes([1, int(c)])
        elif isinstance(c, (int, float)):
            out += b'\x03' + struct.pack('<f', float(c))
        else:
            out += b'\x04' + _w_string(c)
    out += struct.pack('<i', len(f.protos)) + b''.join(write_function(p) for p in f.protos)
    out += struct.pack('<i', len(f.lineinfo)) + b''.join(struct.pack('<i', x) for x in f.lineinfo)
    out += struct.pack('<i', len(f.locvars))
    for name, a, b in f.locvars:
        out += _w_string(name) + struct.pack('<ii', a, b)
    out += struct.pack('<i', len(f.upvals)) + b''.join(_w_string(u) for u in f.upvals)
    return bytes(out)


def dump_bytes(f):
    """Serialize a prototype back to a .clu (same header as the game's scripts)."""
    return b'\x1bLuaQ\x00\x01\x04\x04\x04\x04\x00' + write_function(f)


def const_index(f, value):
    """Index of a constant, appended if missing."""
    for k, c in enumerate(f.consts):
        if c == value and type(c) is type(value):
            return k
    f.consts.append(value)
    return len(f.consts) - 1


def enc_abx(op, a, bx):
    return OPS.index(op) | (a << 6) | (bx << 14)


def enc_abc(op, a, b, c):
    return OPS.index(op) | (a << 6) | (c << 14) | (b << 23)


JUMPS = ('JMP', 'FORPREP', 'FORLOOP')        # sBx-relative jumps (TFORLOOP/EQ/LT/LE/TEST skip +1)


def splice_code(f, at, delete, instrs):
    """Replace f.code[at:at+delete] by INSTRS, relocating every relative jump crossing the
    splice. Jumps may not land inside the replaced range."""
    n = len(instrs) - delete
    for pc, i in enumerate(f.code):
        if at <= pc < at + delete:
            continue
        op = OPS[i & 0x3F]
        if op in JUMPS:
            sbx = (i >> 14) - 131071
            target = pc + 1 + sbx
            if at < target < at + delete:
                raise ValueError('a jump lands inside the spliced range')
            if pc < at and target >= at + delete:
                sbx += n
            elif target <= at and pc >= at + delete:
                sbx -= n
            f.code[pc] = (i & 0x3FFF) | ((sbx + 131071) << 14)
        elif op in ('EQ', 'LT', 'LE', 'TEST', 'TESTSET', 'TFORLOOP', 'LOADBOOL') and pc + 1 == at:
            raise ValueError('splice right after a conditional skip')
    f.code[at:at + delete] = instrs
    if f.lineinfo:                      # game scripts are stripped (no debug info)
        line = f.lineinfo[min(at, len(f.lineinfo) - 1)]
        f.lineinfo[at:at + delete] = [line] * len(instrs)


def insert_code(f, at, instrs):
    """Insert instructions before index AT, relocating every relative jump that crosses it."""
    splice_code(f, at, 0, instrs)


def _list_constructor(f, global_name):
    for k, i in enumerate(f.code):
        if OPS[i & 0x3F] == 'SETGLOBAL' and f.consts[i >> 14] == global_name:
            setlist = k - 1
            break
    else:
        raise ValueError(f'{global_name} not assigned in this function')
    if OPS[f.code[setlist] & 0x3F] != 'SETLIST':
        raise ValueError('not a list constructor')
    newtable = max(k for k in range(setlist) if OPS[f.code[k] & 0x3F] == 'NEWTABLE')
    return newtable, setlist


def read_list_constructor(f, global_name):
    """Constant values of a NEWTABLE/LOADK.../SETLIST/SETGLOBAL list."""
    newtable, setlist = _list_constructor(f, global_name)
    return [f.consts[i >> 14] for i in f.code[newtable + 1:setlist]]


def set_list_constructor(f, global_name, values):
    """Rewrite a constant list constructor with VALUES (any length >= 1)."""
    newtable, setlist = _list_constructor(f, global_name)
    body = f.code[newtable + 1:setlist]
    if any(OPS[i & 0x3F] != 'LOADK' for i in body):
        raise ValueError(f'{global_name}: not a constant list')
    a = (f.code[setlist] >> 6) & 0xFF
    if not values or a + len(values) + 1 > 255 or len(values) > 511:
        raise ValueError('unsupported list length')
    new = [enc_abx('LOADK', a + 1 + k, const_index(f, v)) for k, v in enumerate(values)]
    splice_code(f, newtable + 1, len(body), new)
    setlist = newtable + 1 + len(new)
    f.code[setlist] = enc_abc('SETLIST', a, len(values), 1)
    t = f.code[newtable]
    f.code[newtable] = enc_abc('NEWTABLE', (t >> 6) & 0xFF, min(len(values), 0x1FF), (t >> 14) & 0x1FF)
    f.maxstack = max(f.maxstack, a + len(values) + 1)


def append_to_list_constructor(f, global_name, values):
    """Append VALUES (str or numbers) to a table built in F as
    NEWTABLE / LOADK... / SETLIST / SETGLOBAL name. Jumps crossing the insertion are relocated."""
    for k, i in enumerate(f.code):
        if OPS[i & 0x3F] == 'SETGLOBAL' and f.consts[i >> 14] == global_name:
            setglobal = k
            break
    else:
        raise ValueError(f'{global_name} not assigned in this function')
    setlist = setglobal - 1
    if OPS[f.code[setlist] & 0x3F] != 'SETLIST':
        raise ValueError('not a list constructor')
    newtable = max(k for k in range(setlist) if OPS[f.code[k] & 0x3F] == 'NEWTABLE')
    i = f.code[setlist]
    a, n = (i >> 6) & 0xFF, (i >> 23) & 0x1FF
    if n == 0 or ((i >> 14) & 0x1FF) != 1:
        raise ValueError('unsupported SETLIST form')
    total = n + len(values)
    if a + total + 1 > 255 or total > 511:
        raise ValueError('list too long for a single SETLIST')
    new = [enc_abx('LOADK', a + n + 1 + k, const_index(f, v)) for k, v in enumerate(values)]
    insert_code(f, setlist, new)
    f.code[setlist + len(new)] = enc_abc('SETLIST', a, total, 1)
    t = f.code[newtable]
    f.code[newtable] = enc_abc('NEWTABLE', (t >> 6) & 0xFF, min(total, 0x1FF), (t >> 14) & 0x1FF)
    f.maxstack = max(f.maxstack, a + total + 1)


def rk(f, x):
    return repr(f.consts[x - 256]) if x >= 256 else f'R{x}'


def fmt(f, i):
    op = OPS[i & 0x3F]
    a, c, b, bx = (i >> 6) & 0xFF, (i >> 14) & 0x1FF, (i >> 23) & 0x1FF, i >> 14
    if op in ('LOADK', 'GETGLOBAL', 'SETGLOBAL'):
        return f'{op:10s} R{a} {f.consts[bx]!r}'
    if op in ('JMP', 'FORLOOP', 'FORPREP'):
        return f'{op:10s} R{a} {bx - 131071:+d}'
    if op == 'CLOSURE':
        return f'{op:10s} R{a} proto[{bx}]'
    if op in ('GETTABLE', 'SELF'):
        return f'{op:10s} R{a} R{b}[{rk(f, c)}]'
    if op == 'SETTABLE':
        return f'{op:10s} R{a}[{rk(f, b)}] = {rk(f, c)}'
    if op in ('ADD', 'SUB', 'MUL', 'DIV', 'MOD', 'POW', 'EQ', 'LT', 'LE'):
        return f'{op:10s} {a} {rk(f, b)} {rk(f, c)}'
    return f'{op:10s} {a} {b} {c}'


def dump(f, path='main', out=print):
    name = f'{path} (lines {f.line}-{f.lastline}, {f.nparams} params)'
    out(f'\n=== function {name}')
    for k, i in enumerate(f.code):
        out(f'  {k:4d}  {fmt(f, i)}')
    for n, p in enumerate(f.protos):
        dump(p, f'{path}/{n}', out)


def calls(f, path='main', out=print):
    """Symbolic evaluation of straight-line code: print global calls with constant args."""
    regs = {}
    for i in f.code:
        op = OPS[i & 0x3F]
        a, c, b, bx = (i >> 6) & 0xFF, (i >> 14) & 0x1FF, (i >> 23) & 0x1FF, i >> 14
        if op == 'LOADK':
            regs[a] = repr(f.consts[bx])
        elif op == 'GETGLOBAL':
            regs[a] = f.consts[bx]
        elif op == 'GETTABLE':
            key = rk(f, c)
            name = key.strip(chr(39))
            regs[a] = (f'{regs.get(b, "?")}.{name}' if key != name and re.fullmatch(r'[A-Za-z_]\w*', name)
                       else f'{regs.get(b, "?")}[{key}]')
        elif op == 'MOVE':
            regs[a] = regs.get(b, f'R{b}')
        elif op == 'LOADNIL':
            for r in range(a, b + 1):
                regs[r] = 'nil'
        elif op == 'LOADBOOL':
            regs[a] = 'true' if b else 'false'
        elif op == 'NEWTABLE':
            regs[a] = '{}'
        elif op == 'CLOSURE':
            regs[a] = f'function<{path}/{bx}>'
        elif op in ('CALL', 'TAILCALL'):
            nargs = (b - 1) if b else 0
            args = ', '.join(str(regs.get(a + 1 + k, f'R{a + 1 + k}')) for k in range(nargs))
            out(f'{path}: {regs.get(a, f"R{a}")}({args})')
            regs[a] = f'<ret {regs.get(a, "?")}>'
        elif op == 'SETGLOBAL':
            out(f'{path}: {f.consts[bx]} = {regs.get(a, f"R{a}")}')
        elif op == 'SETTABLE':
            out(f'{path}:   {regs.get(a, f"R{a}")}[{rk(f, b)}] = '
                f'{regs.get(c, rk(f, c)) if c < 256 else rk(f, c)}')
    for n, p in enumerate(f.protos):
        calls(p, f'{path}/{n}', out)


def emit_lua(f):
    """Lua source for a straight-line script made only of global calls with constant arguments
    (GameSetup, RoundSetup, QuestionCategories...). Refuses anything with control flow."""
    if f.protos or any(OPS[i & 0x3F] in ('JMP', 'EQ', 'LT', 'LE', 'TEST', 'TESTSET', 'FORLOOP',
                                          'FORPREP', 'TFORLOOP', 'CLOSURE', 'SETTABLE', 'NEWTABLE')
                       for i in f.code):
        raise ValueError('script has functions/tables/control flow: not a pure call list')
    lines = []
    calls(f, out=lines.append)
    out = []
    for l in lines:
        body = l.split(': ', 1)[1]
        if '<ret' in body or re.match(r'R\d+\(', body) or re.search(r'[(, ]R\d+[,)]', body):
            raise ValueError(f'unsupported statement: {body}')
        out.append(body.replace('True', 'true').replace('False', 'false').replace('None', 'nil'))
    return '\n'.join(out) + '\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('file')
    ap.add_argument('member', nargs='?')
    ap.add_argument('--pak', action='store_true', help='FILE is a PAK, MEMBER the script inside')
    ap.add_argument('--calls', action='store_true')
    ap.add_argument('--emit-lua', action='store_true', help='Lua source of a pure call-list script')
    ap.add_argument('--roundtrip', action='store_true', help='check that writing back gives the same bytes')
    a = ap.parse_args()
    data = zipfile.ZipFile(a.file).read(a.member) if a.pak else open(a.file, 'rb').read()
    f = load(data)
    if a.roundtrip:
        print('identical' if dump_bytes(f) == data else 'DIFFERENT')
        return
    if a.emit_lua:
        sys.stdout.write(emit_lua(f))
    else:
        (calls if a.calls else dump)(f)


if __name__ == '__main__':
    main()
