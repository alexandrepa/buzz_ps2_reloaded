#!/usr/bin/env python3
"""Offsets of the RenderWare structures (PS2, sky2): compiles the SDK headers (your own licensed SDK, not provided) as
32-bit code for the EE and reads the members from the object's DWARF. Nothing from the headers is copied: only names,
offsets and sizes, as Markdown tables.

EE (R5900, ee-gcc): pointers and int are 32 bits, long is 64 bits, doubles and 64-bit values are 8-aligned, 128-bit
values 16-aligned. Hence gcc -m32 -malign-double, `long` rewritten to `long long` after preprocessing, and stub system
headers.
Usage: rwlayout.py SKY2_INCLUDE [--out docs/RW_LAYOUT.md] [--json layout.json] [--check]
  --check: size checks (exit code); --json: {type: {size, fields: {field: [offset, size]}}} for rwwalk.py
"""
import sys, os, re, json, subprocess, tempfile
from elftools.elf.elffile import ELFFile

HEADERS = ['rwcore.h', 'rpworld.h', 'rpskin.h', 'rphanim.h', 'rpmatfx.h', 'rpusrdat.h']
# (title, C type) in document order; an opaque type (declared only) is flagged as such
STRUCTS = [
    ('Objects and frames', ['RwObject', 'RwObjectHasFrame', 'RwLLLink', 'RwLinkList', 'RwV3d', 'RwMatrix', 'RwFrame']),
    ('Atomics and clumps', ['RpAtomic', 'RpInterpolator', 'RpClump', 'RwSphere', 'RwResEntry']),
    ('Geometry', ['RpGeometry', 'RpMorphTarget', 'RpTriangle', 'RwTexCoords', 'RwRGBA', 'RpMaterialList']),
    ('Materials and textures', ['RpMaterial', 'RwSurfaceProperties', 'RwTexture', 'RwRaster', 'RwTexDictionary']),
    ('Meshes', ['RpMeshHeader', 'RpMesh']),
    ('Camera and lights', ['RwCamera', 'RwFrustumPlane', 'RwPlane', 'RwBBox', 'RpLight']),
    ('Skin and animation', ['RpSkin', 'RpHAnimHierarchy', 'RpHAnimNodeInfo', 'RtAnimInterpolator', 'RtAnimInterpolatorInfo']),
]
EXTRA = ['_SkyRasterExt', 'RxPS2AllPipeData', 'rwPS2AllResEntryHeader', 'RxPS2Mesh', 'RxPS2DMASessionRecord',
         'rwPS2AllFieldRec', 'RpSkinGeometry', 'RpMatFXMaterialData']
EETYPES = """#ifndef EETYPES_STUB
#define EETYPES_STUB
typedef unsigned char u_char; typedef unsigned short u_short; typedef unsigned int u_int; typedef unsigned long u_long;
typedef unsigned int u_long128 __attribute__((vector_size(16)));
typedef int long128 __attribute__((vector_size(16)));
#endif
"""
LIBC = "typedef struct _FILE FILE; typedef unsigned int size_t;\n"

def build(inc, tmp):
    stub = os.path.join(tmp, 'inc')
    os.makedirs(os.path.join(tmp, 'gcc', 'ee', 'include'))
    os.makedirs(stub)
    open(os.path.join(stub, 'eetypes.h'), 'w').write(EETYPES)
    for h in ('stdio.h', 'stdlib.h', 'string.h', 'math.h', 'mathf.h'):
        open(os.path.join(stub, h), 'w').write('#pragma once\n' + LIBC)
    open(os.path.join(tmp, 'gcc', 'ee', 'include', 'string.h'), 'w').write('#pragma once\n' + LIBC)
    src = os.path.join(tmp, 'l.c')
    names = [t for _, ts in STRUCTS for t in ts] + EXTRA
    with open(src, 'w') as f:
        f.write(''.join('#include "%s"\n' % h for h in HEADERS))
    cflags = ['-m32', '-malign-double', '-D__R5900__', '-nostdinc', '-I' + stub, '-I' + inc,
              '-isystem', subprocess.run(['gcc', '-print-file-name=include'], capture_output=True, text=True).stdout.strip()]
    pre = subprocess.run(['gcc', '-E', '-P'] + cflags + [src], capture_output=True, text=True)
    if pre.returncode:
        sys.exit(pre.stderr[-2000:])
    # long (64 bits on the EE) -> long long, unless already long long or long double
    text = re.sub(r'(?<!long )\blong\b(?!\s+(?:long|double)\b)', 'long long', pre.stdout)
    known = set(re.findall(r'\b(\w+)\b', text))
    # one pointer per existing type, to force its DWARF
    text += ''.join('%s *rwlayout_%d;\n' % (t, i) for i, t in enumerate(names) if t in known)
    pc = os.path.join(tmp, 'l.i')
    open(pc, 'w').write(text)
    obj = os.path.join(tmp, 'l.o')
    r = subprocess.run(['gcc', '-x', 'c', '-m32', '-malign-double', '-g', '-fno-eliminate-unused-debug-types',
                        '-w', '-c', pc, '-o', obj], capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr[-2000:])
    return obj

def dwarf_types(obj):
    """name -> (size, [(offset, bits, name, type, size)]) or None if opaque."""
    with open(obj, 'rb') as f:
        dw = ELFFile(f).get_dwarf_info()
        out = {}
        for cu in dw.iter_CUs():
            by_off = {d.offset: d for d in cu.iter_DIEs()}
            def attr(d, a):
                v = d.attributes.get(a)
                return v.value if v else None
            def deref(d):
                o = attr(d, 'DW_AT_type')
                return by_off.get(o + cu.cu_offset) if o is not None else None
            def tname(d):
                if d is None:
                    return 'void'
                t = d.tag
                n = attr(d, 'DW_AT_name')
                n = n.decode() if n else None
                if t == 'DW_TAG_pointer_type':
                    s = deref(d)
                    return ('fn' if s is not None and s.tag == 'DW_TAG_subroutine_type' else tname(s)) + ' *'
                if t in ('DW_TAG_const_type', 'DW_TAG_volatile_type'):
                    return tname(deref(d))
                if t == 'DW_TAG_array_type':
                    dims = ''.join('[%d]' % (attr(c, 'DW_AT_upper_bound') + 1) for c in d.iter_children()
                                   if c.tag == 'DW_TAG_subrange_type' and attr(c, 'DW_AT_upper_bound') is not None)
                    return tname(deref(d)) + dims
                if t == 'DW_TAG_structure_type':
                    return 'struct ' + (n or '{…}')
                if t == 'DW_TAG_union_type':
                    return 'union ' + (n or '{…}')
                if t == 'DW_TAG_enumeration_type':
                    return 'enum ' + (n or '{…}')
                return n or '?'
            def tsize(d):
                while d is not None:
                    s = attr(d, 'DW_AT_byte_size')
                    if s is not None:
                        if d.tag == 'DW_TAG_array_type':
                            break
                        return s
                    if d.tag == 'DW_TAG_array_type':
                        n = 1
                        for c in d.iter_children():
                            if c.tag == 'DW_TAG_subrange_type' and attr(c, 'DW_AT_upper_bound') is not None:
                                n *= attr(c, 'DW_AT_upper_bound') + 1
                        return n * (tsize(deref(d)) or 0)
                    d = deref(d)
                return None
            def members(d, base=0, prefix=''):
                rows = []
                for m in d.iter_children():
                    if m.tag != 'DW_TAG_member':
                        continue
                    loc = attr(m, 'DW_AT_data_member_location') or 0
                    bits = None
                    if attr(m, 'DW_AT_bit_size') is not None:
                        bo = attr(m, 'DW_AT_data_bit_offset')
                        bits = (bo % 32 if bo is not None else 0, attr(m, 'DW_AT_bit_size'))
                        loc = bo // 32 * 4 if bo is not None else loc
                    n = attr(m, 'DW_AT_name')
                    t = deref(m)
                    while t is not None and t.tag in ('DW_TAG_const_type', 'DW_TAG_volatile_type'):
                        t = deref(t)
                    if n is None and t is not None and t.tag in ('DW_TAG_structure_type', 'DW_TAG_union_type'):
                        rows += members(t, base + loc, prefix)   # anonymous member: flattened
                        continue
                    rows.append((base + loc, bits, prefix + (n.decode() if n else '?'), tname(t), tsize(t)))
                return rows
            for d in by_off.values():
                if d.tag == 'DW_TAG_typedef' and attr(d, 'DW_AT_name'):
                    name = attr(d, 'DW_AT_name').decode()
                    t = deref(d)
                    while t is not None and t.tag == 'DW_TAG_typedef':
                        t = deref(t)
                    if t is None or t.tag not in ('DW_TAG_structure_type', 'DW_TAG_union_type'):
                        continue
                    if attr(t, 'DW_AT_declaration'):
                        out.setdefault(name, None)
                    else:
                        out[name] = (attr(t, 'DW_AT_byte_size'), members(t))
            for d in by_off.values():   # struct Name without typedef
                if d.tag == 'DW_TAG_structure_type' and attr(d, 'DW_AT_name'):
                    name = attr(d, 'DW_AT_name').decode()
                    if out.get(name) is None and not attr(d, 'DW_AT_declaration'):
                        out[name] = (attr(d, 'DW_AT_byte_size'), members(d))
                    elif attr(d, 'DW_AT_declaration'):
                        out.setdefault(name, None)
    return out

def table(name, info):
    if name not in info:
        return '### `%s`\n\nabsent from the public headers.\n' % name
    if info[name] is None:
        return '### `%s`\n\nopaque (declared only): internal offsets to be established in game.\n' % name
    size, rows = info[name]
    out = ['### `%s` (%s bytes)\n' % (name, size), '| Offset | Size | Field | Type |', '|---:|---:|---|---|']
    for off, bits, n, t, sz in rows:
        o = '0x%02x' % off + (' : %d+%d bits' % bits if bits else '')
        out.append('| %s | %s | `%s` | `%s` |' % (o, '' if bits else (sz if sz is not None else '?'), n, t.replace('|', '\\|')))
    return '\n'.join(out) + '\n'

MARK = '<!-- Tables generated by tools/rwsig/rwlayout.py: do not edit by hand below. -->'
# Expected sizes on the EE (overall check of the model): basic types
CHECKS = {'RwV3d': 12, 'RwMatrix': 64, 'RwLLLink': 8, 'RwSphere': 16, 'RwRGBA': 4, 'RwTexCoords': 8}

def main():
    inc = sys.argv[1]
    out = sys.argv[sys.argv.index('--out') + 1] if '--out' in sys.argv else None
    with tempfile.TemporaryDirectory() as tmp:
        info = dwarf_types(build(inc, tmp))
    bad = ['%s=%s (expected %d)' % (k, info.get(k) and info[k][0], v) for k, v in CHECKS.items()
           if not info.get(k) or info[k][0] != v]
    if '--check' in sys.argv:
        print('checks: ' + ('OK' if not bad else 'FAILED ' + ', '.join(bad)))
        sys.exit(1 if bad else 0)
    if '--json' in sys.argv:
        with open(sys.argv[sys.argv.index('--json') + 1], 'w') as f:
            json.dump({n: dict(size=v[0], fields={r[2]: [r[0], r[4]] for r in v[1] if not r[1]})
                       for n, v in info.items() if v}, f)
    parts = []
    for title, names in STRUCTS:
        parts.append('## %s\n\n' % title + '\n'.join(table(n, info) for n in names))
    extra = [n for n in EXTRA if info.get(n)]
    if extra:
        parts.append('## Internal structures present in the headers\n\n' + '\n'.join(table(n, info) for n in extra))
    text = MARK + '\n\n' + '\n'.join(parts)
    if out:
        head = open(out).read().split(MARK)[0] if os.path.exists(out) else ''
        open(out, 'w').write(head + text)
    else:
        sys.stdout.write(text)
    if bad:
        print('failed checks: ' + ', '.join(bad), file=sys.stderr)

main()
