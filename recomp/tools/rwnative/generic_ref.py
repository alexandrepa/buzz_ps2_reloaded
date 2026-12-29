#!/usr/bin/env python3
"""Reference model of RenderWare's G3_GenericPER VU1 pipeline (sky2 PDS), checked against the VU1 output of recorded
batches (vu1_snap_*.bin). It is the specification for the native (GPU) version of the pipeline.

Per input vertex (4 qwords at TOP: xyz float, uv float, rgba int, normal int /128):
  clip   = (x, y, z, 1) . M, M = rows q3f0..q3f3          q = 1 / clip.w
  GS x   = offX + camW * (clip.x * q - 0.5)                offX, offY = q3f9.xy, camW, camH = q3f7.xy
  GS y   = offY + camH * (clip.y * q - 0.5)                (written as 12.4 fixed point, truncated)
  GS z   = camZ * q + zShift                               camZ = q3f7.z, zShift = q3f8.z (then 12.4 like x, y)
  ST, Q  = u * q, v * q, q
  colour = prelit rgba; for each point light (type 128) of the list at q3d4 (2 qwords: colour + type, position +
           radius; ends with a zero qword), the light position is taken to object space by rows q3d0..q3d3 and
           colour = max(colour + lightColour * diffuse * max(N.L, 0) * (1/|L| - 1/radius), colour)
           with L = lightPos - vertex (not normalised), diffuse = q3fc.z, N = normal / 128
  RGBA   = int(min(colour, 255) * q3fb)  (alpha: int(min(prelit alpha, 255) * q3fb))

Usage: generic_ref.py SNAPSHOT...   (only batches whose output has one vertex per input are checked: no clipping)
"""
import math
import sys

import numpy as np

from rwsnap import Snap

f32 = np.float32
GENERIC_PER = 'vu1prog_8053efb750949ece.bin'  # code image of the PDS G3_GenericPER microcode in Buzz


def lights_of(s):
    rows = [s.qf(0x3d0 + i) for i in range(4)]
    out = []
    q = 0x3d4
    while any(s.qi(q)):
        colour, kind, pos = s.qf(q), s.qi(q)[3], s.qf(q + 1)
        obj = [pos[0] * rows[0][k] + pos[1] * rows[1][k] + pos[2] * rows[2][k] + rows[3][k] for k in range(3)]
        out.append((kind, colour[:3], obj, pos[3] * rows[0][3]))
        q += 2
    return out


def shade(s, v, lights):
    diffuse = s.qf(0x3fc)[2]
    scale = s.qf(0x3fb)
    col = [float(a) for a in v['rgba'][:3]]
    n = [a / 128 for a in v['n']]
    for kind, colour, pos, radius in lights:
        if kind != 128:
            raise NotImplementedError(f'light type {kind}')
        L = [pos[i] - v['xyz'][i] for i in range(3)]
        d = math.sqrt(sum(a * a for a in L))
        dot = max(0.0, sum(n[i] * L[i] for i in range(3)))
        col = [max(col[i] + colour[i] * diffuse * dot * (1 / d - 1 / radius), col[i]) for i in range(3)]
    rgb = [int(min(col[i], 255.0) * scale[i]) for i in range(3)]
    return rgb + [int(min(float(v['rgba'][3]), 255.0) * scale[3])]


def project(s, v):
    M = np.array([s.qf(0x3f0 + i) for i in range(4)], dtype=f32)
    cam, zshift, off = s.qf(0x3f7), s.qf(0x3f8)[2], s.qf(0x3f9)
    clip = np.array(list(v['xyz']) + [1.0], dtype=f32) @ M
    q = f32(1) / clip[3]
    x = f32(off[0]) + f32(cam[0]) * (clip[0] * q - f32(0.5))
    y = f32(off[1]) + f32(cam[1]) * (clip[1] * q - f32(0.5))
    z = f32(cam[2]) * q + f32(zshift)
    return x, y, z, q


def is_generic_per(s, image):
    return sum(1 for i in range(0, 16384, 32) if s.code[i:i + 32] == image[i:i + 32]) >= 480


def check(path, image):
    s = Snap(path)
    if not is_generic_per(s, image):
        return None
    _, tag, out = s.output()
    ins = s.inputs()
    if not out or len(out) != len(ins):
        return None
    lights = lights_of(s)
    worst = dict(xy=0.0, z=0.0, q=0.0, st=0.0, rgba=0)
    for v, o in zip(ins, out):
        x, y, z, q = project(s, v)
        worst['xy'] = max(worst['xy'], abs(x - o['x']), abs(y - o['y']))
        worst['z'] = max(worst['z'], abs(z * 16 - o['z']) / max(1, o['z']))
        worst['q'] = max(worst['q'], abs(q - o['q']) / o['q'])
        for a, b in ((v['uv'][0] * q, o['s']), (v['uv'][1] * q, o['t'])):
            worst['st'] = max(worst['st'], abs(a - b) / max(1e-9, abs(b)))
        worst['rgba'] = max(worst['rgba'], max(abs(a - b) for a, b in zip(shade(s, v, lights), o['rgba'])))
    return len(ins), worst


def main():
    import os
    here = os.path.dirname(os.path.abspath(__file__))
    image = open(os.path.join(here, '..', '..', 'disc', GENERIC_PER), 'rb').read()
    ok = True
    for path in sys.argv[1:]:
        r = check(path, image)
        if r is None:
            continue
        n, w = r
        good = w['xy'] <= 1 / 16 and w['z'] < 1e-4 and w['q'] < 1e-6 and w['st'] < 1e-6 and w['rgba'] == 0
        ok &= good
        print(f"{'ok  ' if good else 'FAIL'} {path}: {n} vertices, xy {w['xy']:.4f} px, z {w['z']:.1e}, "
              f"q {w['q']:.1e}, st {w['st']:.1e}, rgba {w['rgba']}")
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
