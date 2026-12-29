#!/usr/bin/env python3
"""Checks the offsets of rwlayout.py against a RDRAM dump (ctl.py "ramdump"): finds live RpAtomic, RwCamera and RpLight
objects by their object type, then checks the links between structures (frame, geometry, morph targets, meshes,
materials, textures, rasters, clump) and the plausibility of the values. A wrong offset breaks the chain.
Usage: rwwalk.py RDRAM LAYOUT.json [--sym port/rw_symbols.csv] [--data port/rw_data.csv] [--show 3]
"""
import sys, os, json, struct, math, csv, bisect, collections

RAM = 32 << 20
rwFRAME, rpATOMIC, rpCLUMP, rpLIGHT, rwCAMERA, rpWORLD, rpGEOMETRY = 0, 1, 2, 3, 4, 7, 8

def opt(name, default):
    return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else default

mem = open(sys.argv[1], 'rb').read()
L = json.load(open(sys.argv[2]))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
syms = sorted((int(r['adresse'], 16), int(r['taille']), r['nom'])
              for r in csv.DictReader(open(opt('--sym', os.path.join(ROOT, 'port', 'rw_symbols.csv')))))
sym_at = {a: n for a, _, n in syms}
show = int(opt('--show', 3))

def off(t, f):
    """Offset of a field, dotted path allowed: off('RpAtomic', 'object.object.parent')."""
    o = 0
    for part in f.split('.'):
        o += L[t]['fields'][part][0]
        sub = {'object': {'RpAtomic': 'RwObjectHasFrame', 'RpLight': 'RwObjectHasFrame', 'RwCamera': 'RwObjectHasFrame'}}
        t = sub.get(part, {}).get(t, 'RwObject' if part == 'object' else t)
    return o

def u32(a):
    a &= 0x1FFFFFF
    return struct.unpack_from('<I', mem, a)[0] if a + 4 <= RAM else None
def u16(a):
    return struct.unpack_from('<H', mem, a & 0x1FFFFFF)[0]
def s16(a):
    return struct.unpack_from('<h', mem, a & 0x1FFFFFF)[0]
def u8(a):
    return mem[a & 0x1FFFFFF]
def f32(a):
    return struct.unpack_from('<f', mem, a & 0x1FFFFFF)[0]
def v3(a):
    return struct.unpack_from('<3f', mem, a & 0x1FFFFFF)
def ptr(p):
    return p is not None and 0x100000 <= (p & 0x1FFFFFF) < RAM and p & 3 == 0 and p < 0x2000000
def cstr(a, n=32):
    b = mem[a & 0x1FFFFFF:(a & 0x1FFFFFF) + n].split(b'\0')[0]
    return b.decode('latin-1') if b and all(32 <= c < 127 for c in b) else None
def finite(*xs):
    return all(math.isfinite(x) and abs(x) < 1e7 for x in xs)

class Fail(Exception):
    pass
def need(cond, what):
    if not cond:
        raise Fail(what)

def check_frame(fr, depth=0):
    need(ptr(fr) and u8(fr + off('RwFrame', 'object.type')) == rwFRAME, 'RwFrame.object.type')
    root = u32(fr + off('RwFrame', 'root'))
    need(ptr(root) and u32(root + off('RwFrame', 'root')) == root, 'RwFrame.root')
    m = fr + off('RwFrame', 'ltm')
    r, up, at, pos = (v3(m + off('RwMatrix', k)) for k in ('right', 'up', 'at', 'pos'))
    need(finite(*r, *up, *at, *pos), 'RwFrame.ltm finite')
    n = [math.sqrt(sum(x * x for x in v)) for v in (r, up, at)]
    need(min(n) > 1e-4, 'RwFrame.ltm non-zero')
    dots = [abs(sum(a * b for a, b in zip(p, q))) / (n[i] * n[j]) for (i, p), (j, q) in
            (((0, r), (1, up)), ((0, r), (2, at)), ((1, up), (2, at)))]
    # orthogonality: indicator only (shear, or an update in progress when the dump was taken)
    return dict(frame=hex(fr), pos=tuple(round(x, 2) for x in pos), scale=round(n[0], 3), ortho=max(dots) < 0.05)

def check_raster(ra):
    need(ptr(ra), 'RwTexture.raster')
    w, h = u32(ra + off('RwRaster', 'width')), u32(ra + off('RwRaster', 'height'))
    d = u32(ra + off('RwRaster', 'depth'))
    need(0 < w <= 2048 and 0 < h <= 2048, 'RwRaster.width/height')
    need(d in (4, 8, 16, 24, 32), 'RwRaster.depth')
    return '%dx%d %d bits' % (w, h, d)

def check_material(ma, texnames):
    need(ptr(ma), 'RpMesh.material')
    rc = s16(ma + off('RpMaterial', 'refCount'))
    need(0 < rc < 10000, 'RpMaterial.refCount')
    sp = [f32(ma + off('RpMaterial', 'surfaceProps') + 4 * i) for i in range(3)]
    need(all(-0.01 <= x <= 10 for x in sp), 'RpMaterial.surfaceProps')
    tx = u32(ma + off('RpMaterial', 'texture'))
    if tx:
        need(ptr(tx), 'RpMaterial.texture')
        name = cstr(tx + off('RwTexture', 'name'))
        need(name, 'RwTexture.name')
        trc = u32(tx + off('RwTexture', 'refCount'))
        need(0 < trc < 100000, 'RwTexture.refCount')
        texnames.append('%s (%s)' % (name, check_raster(u32(tx + off('RwTexture', 'raster')))))

def check_atomic(a):
    o = 'object.object.'
    need(u8(a + off('RpAtomic', o + 'type')) == rpATOMIC, 'type')
    fr = u32(a + off('RpAtomic', o + 'parent'))
    info = dict(atomic=hex(a))
    info.update(check_frame(fr))
    g = u32(a + off('RpAtomic', 'geometry'))
    need(ptr(g) and u8(g + off('RpGeometry', 'object.type')) == rpGEOMETRY, 'RpAtomic.geometry')
    nv, nt = u32(g + off('RpGeometry', 'numVertices')), u32(g + off('RpGeometry', 'numTriangles'))
    nm, ntc = u32(g + off('RpGeometry', 'numMorphTargets')), u32(g + off('RpGeometry', 'numTexCoordSets'))
    need(0 < nv < 65536 and nt < 200000 and 0 < nm <= 256 and ntc <= 8, 'RpGeometry.num*')
    rc = s16(g + off('RpGeometry', 'refCount'))
    need(0 < rc < 10000, 'RpGeometry.refCount')
    mt = u32(g + off('RpGeometry', 'morphTarget'))
    need(ptr(mt) and u32(mt + off('RpMorphTarget', 'parentGeom')) == g, 'RpMorphTarget.parentGeom')
    gs = mt + off('RpMorphTarget', 'boundingSphere')
    asph = a + off('RpAtomic', 'boundingSphere')
    rad = f32(gs + off('RwSphere', 'radius'))
    need(finite(rad, *v3(gs)) and rad > 0, 'RpMorphTarget.boundingSphere')
    need(abs(f32(asph + off('RwSphere', 'radius')) - rad) <= 1e-3 * max(1, rad), 'RpAtomic.boundingSphere = geometry')
    ml = g + off('RpGeometry', 'matList')
    mats, nmat = u32(ml + off('RpMaterialList', 'materials')), u32(ml + off('RpMaterialList', 'numMaterials'))
    need(0 < nmat <= 256 and ptr(mats), 'RpMaterialList')
    matset = {u32(mats + 4 * i) for i in range(nmat)}
    mh = u32(g + off('RpGeometry', 'mesh'))
    need(ptr(mh), 'RpGeometry.mesh')
    nmesh = u16(mh + off('RpMeshHeader', 'numMeshes'))
    need(0 < nmesh <= 256, 'RpMeshHeader.numMeshes')
    total = u32(mh + off('RpMeshHeader', 'totalIndicesInMesh'))
    first = mh + L['RpMeshHeader']['size'] + u32(mh + off('RpMeshHeader', 'firstMeshOffset'))
    texnames, s = [], 0
    for i in range(nmesh):
        me = first + i * L['RpMesh']['size']
        s += u32(me + off('RpMesh', 'numIndices'))
        ma = u32(me + off('RpMesh', 'material'))
        need(ma in matset, 'RpMesh.material in RpMaterialList')
        check_material(ma, texnames)
    need(s == total, 'sum of RpMesh.numIndices = totalIndicesInMesh')
    cl = u32(a + off('RpAtomic', 'clump'))
    if cl:
        need(ptr(cl) and u8(cl + off('RpClump', 'object.type')) == rpCLUMP, 'RpAtomic.clump')
        # the clump's atomic list contains this link
        head = cl + off('RpClump', 'atomicList')
        link, seen, ok = u32(head), 0, False
        while ptr(link) and link != head and seen < 4096:
            ok |= link == a + off('RpAtomic', 'inClumpLink')
            link, seen = u32(link), seen + 1
        need(ok, 'RpClump.atomicList contains RpAtomic.inClumpLink')
    in_frame(a, 'RpAtomic')
    cb = u32(a + off('RpAtomic', 'renderCallBack'))
    need(0x100000 <= cb < 0x400000, 'RpAtomic.renderCallBack')
    pipe = u32(a + off('RpAtomic', 'pipeline'))
    need(pipe == 0 or ptr(pipe), 'RpAtomic.pipeline')
    info.update(vertices=nv, triangles=nt, morph=nm, meshes=nmesh, indices=total, clump=hex(cl) if cl else '-',
                render=sym_at.get(cb, hex(cb)), pipeline=hex(pipe), textures=texnames[:3])
    return info

def check_camera(c):
    need(u8(c + off('RwCamera', 'object.object.type')) == rwCAMERA, 'type')
    check_frame(u32(c + off('RwCamera', 'object.object.parent')))
    in_frame(c, 'RwCamera')
    n, f = f32(c + off('RwCamera', 'nearPlane')), f32(c + off('RwCamera', 'farPlane'))
    need(finite(n, f) and 0 < n < f, 'RwCamera.near/farPlane')
    fog = f32(c + off('RwCamera', 'fogPlane'))
    need(finite(fog), 'RwCamera.fogPlane')
    vw = [f32(c + off('RwCamera', 'viewWindow') + 4 * i) for i in range(2)]
    need(finite(*vw) and min(vw) > 0, 'RwCamera.viewWindow')
    rv = [f32(c + off('RwCamera', 'recipViewWindow') + 4 * i) for i in range(2)]
    need(all(abs(a * b - 1) < 1e-3 for a, b in zip(vw, rv)), 'RwCamera.recipViewWindow = 1/viewWindow')
    fb = u32(c + off('RwCamera', 'frameBuffer'))
    ras = check_raster(fb) if fb else '-'
    pt = u32(c + off('RwCamera', 'projectionType'))
    need(pt in (1, 2), 'RwCamera.projectionType')
    return dict(camera=hex(c), near=round(n, 3), far=round(f, 1), view=tuple(round(x, 3) for x in vw),
                projection='perspective' if pt == 1 else 'parallel', buffer=ras)

def in_frame(obj, t):
    """Reverse link: the objectList of the object's frame contains its lFrame."""
    fr = u32(obj + off(t, 'object.object.parent'))
    lf = obj + off(t, 'object.lFrame')
    need(lf in walk(fr + off('RwFrame', 'objectList'), 0), '%s.lFrame in RwFrame.objectList' % t)

def check_light(li):
    need(u8(li + off('RpLight', 'object.object.type')) == rpLIGHT, 'type')
    check_frame(u32(li + off('RpLight', 'object.object.parent')))
    in_frame(li, 'RpLight')
    sub = u8(li + off('RpLight', 'object.object.subType'))
    need(sub in (1, 2, 0x80, 0x81, 0x82), 'RpLight.subType')
    col = [f32(li + off('RpLight', 'color') + 4 * i) for i in range(4)]
    need(all(0 <= x <= 1.001 for x in col), 'RpLight.color')
    r = f32(li + off('RpLight', 'radius'))
    need(finite(r) and r >= 0, 'RpLight.radius')
    return dict(light=hex(li), subtype=hex(sub), color=tuple(round(x, 2) for x in col))

def walk(head, field_off, limit=4096):
    """Objects of a RwLinkList (head address) whose link is at offset field_off of the object."""
    link, out = u32(head), []
    while ptr(link) and link != head and len(out) < limit:
        out.append(link - field_off)
        link = u32(link)
    need(link == head, 'RwLinkList closed')
    return out

def check_world(w):
    need(u8(w + off('RpWorld', 'object.type')) == rpWORLD, 'type')
    bb = w + off('RpWorld', 'boundingBox')
    sup, inf = v3(bb + off('RwBBox', 'sup')), v3(bb + off('RwBBox', 'inf'))
    need(finite(*sup, *inf) and all(a >= b for a, b in zip(sup, inf)), 'RpWorld.boundingBox')
    clumps = walk(w + off('RpWorld', 'clumpList'), off('RpClump', 'inWorldLink'))
    need(all(u8(c + off('RpClump', 'object.type')) == rpCLUMP for c in clumps), 'RpWorld.clumpList → RpClump')
    need(len(clumps) == u32(w + off('RpWorld', 'numClumpsInWorld')), 'RpWorld.numClumpsInWorld')
    lights = walk(w + off('RpWorld', 'directionalLightList'), off('RpLight', 'inWorld')) + \
        walk(w + off('RpWorld', 'lightList'), off('RpLight', 'inWorld'))
    li = [check_light(x) for x in lights]
    atoms = [x for c in clumps for x in walk(c + off('RpClump', 'atomicList'), off('RpAtomic', 'inClumpLink'))]
    world_atoms.update(atoms)
    return dict(world=hex(w), clumps=len(clumps), atoms=len(atoms), lights=[(x['subtype'], x['color']) for x in li])

world_atoms = set()
kinds = [('RpAtomic', rpATOMIC, check_atomic), ('RwCamera', rwCAMERA, check_camera), ('RpLight', rpLIGHT, check_light),
         ('RpWorld', rpWORLD, check_world)]
results = collections.defaultdict(list)
fails = collections.defaultdict(collections.Counter)
for a in range(0x100000, RAM - 512, 16):   # RenderWare objects are allocated on 16 bytes
    t = mem[a]
    for name, typ, fn in kinds:
        if t != typ or not (ptr(u32(a + 4)) or (typ == rpWORLD and u32(a + 4) == 0)):
            continue
        try:
            results[name].append(fn(a))
        except Fail as e:
            fails[name][str(e)] += 1
        except (struct.error, IndexError):
            fails[name]['out of memory'] += 1
# Engine globals (RwEngineInstance = &ourGlobals): current camera and world, device (named function pointers)
data = {r['nom']: int(r['adresse'], 16) for r in csv.DictReader(open(opt('--data', os.path.join(ROOT, 'port', 'rw_data.csv'))))}
if 'ourGlobals' in data and 'RwGlobals' in L:
    g = data['ourGlobals']
    try:
        cam, world = u32(g + off('RwGlobals', 'curCamera')), u32(g + off('RwGlobals', 'curWorld'))
        cams = check_camera(cam)['camera'] if cam else '-'
        worlds = check_world(world)['world'] if world else '-'
        dev = g + off('RwGlobals', 'dOpenDevice')
        fps = [(k, u32(dev + o)) for k, (o, sz) in L['RwDevice']['fields'].items() if k.startswith('fp')]
        named = ['%s=%s' % (k, sym_at[v]) for k, v in fps if v in sym_at]
        print('RwGlobals 0x%x: curCamera %s, curWorld %s; device: %d/%d pointers to named functions (%s)'
              % (g, cams, worlds, len(named), len(fps), ', '.join(named[:4])))
    except Fail as e:
        print('RwGlobals: failed %s' % e)
# Plugin extensions: the first plugin of a type is placed right after its structure -> its size as seen by the game
plug = [('skyRasterExt', 0, 'RwRaster'), ('skyCameraExt', 0, 'RwCamera'), ('rwPip2GeometryOffset', 0, 'RpGeometry'),
        ('_rpSkinGlobals', 2, 'RpAtomic')]   # _rpSkinGlobals: engine, geometry, atomic offsets
rows = []
for var, idx, t in plug:
    if var in data and t in L:
        v = u32(data[var] + 4 * idx)
        rows.append('%s=0x%x %s sizeof(%s)=0x%x' % (var, v, '=' if v == L[t]['size'] else '≠', t, L[t]['size']))
print('extensions: ' + ' ; '.join(rows))
ok_atoms = {int(r['atomic'], 16) for r in results['RpAtomic']}
if world_atoms:
    print('world atomics also found by the walk: %d/%d' % (len(world_atoms & ok_atoms), len(world_atoms)))
for name, _, _ in kinds:
    fl = fails[name].most_common(3)
    print('%s: %d valid; main rejections: %s' % (name, len(results[name]), ', '.join('%s %d' % kv for kv in fl) or '-'))
    for r in results[name][:show]:
        print('  ', r)
