#!/usr/bin/env python3
"""Compares, as images, the GIF packets of the VU1 and of the native pipeline for clipped G3_GenericPER batches.

Both packet streams (PACKED ST/RGBAQ/XYZF2, PRIM from the tag, ADC respected) go through the same small rasterizer
(pixel centres, colours, Q and fog interpolated linearly in screen space as on the GS, last triangle wins), then
coverage and values are compared pixel by pixel. Clipping is not bit for bit the VU1's: the new vertices differ, so
a few pixels along clip edges may change. Usage: rwclipcmp.py SNAPSHOT... (needs vu1kick, see build.sh)
"""
import os
import struct
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
KICK = os.path.join(HERE, '..', '..', 'ext', 'PS2Recomp', 'out', 'build-rt', 'vu1kick')


def kicks(snapshot, native):
    with tempfile.NamedTemporaryFile(suffix='.bin') as out:
        env = dict(os.environ, PS2X_RWNATIVE='1' if native else '0', PS2X_RWNATIVE_REPORT='100000')
        subprocess.run([KICK, snapshot, out.name], env=env, check=True, capture_output=True)
        return open(out.name, 'rb').read()


def triangles(data):
    """(x, y, attributes) per drawn triangle vertex: attributes r, g, b, a, q, fog."""
    tris, o = [], 0
    queue, prim = [], 0
    while o + 16 <= len(data):
        lo, hi = struct.unpack_from('<QQ', data, o)
        o += 16
        nloop, nreg, flg = lo & 0x7fff, (lo >> 60) & 15 or 16, (lo >> 58) & 3
        if flg != 0:
            o += nloop * 16
            continue
        if (lo >> 46) & 1 and nloop:
            prim, queue = (lo >> 47) & 0x7ff, []
        regs = [(hi >> (4 * i)) & 15 for i in range(nreg)]
        for _ in range(nloop):
            st = rgba = None
            for r in regs:
                if r == 2:
                    st = struct.unpack_from('<4f', data, o)
                elif r == 1:
                    rgba = struct.unpack_from('<4I', data, o)
                elif r in (4, 5):
                    xyzf = struct.unpack_from('<4I', data, o)
                    v = (xyzf[0] / 16.0, xyzf[1] / 16.0, list(rgba[:4]) + [st[2] if st else 1.0, (xyzf[3] >> 4) & 0xff])
                    queue.append(v)
                    kind = prim & 7
                    adc = (xyzf[3] >> 15) & 1 or r == 5
                    if kind == 3 and len(queue) == 3:
                        if not adc:
                            tris.append(queue[:])
                        queue = []
                    elif kind == 4 and len(queue) >= 3:
                        if not adc:
                            tris.append(queue[-3:])
                        queue = queue[-2:]
                    elif kind == 5 and len(queue) >= 3:
                        if not adc:
                            tris.append([queue[0], queue[-2], queue[-1]])
                        queue = [queue[0], queue[-1]]
                o += 16
    return tris


def raster(tris, box):
    x0, y0, x1, y1 = box
    w, h = x1 - x0, y1 - y0
    cov = np.zeros((h, w), bool)
    val = np.zeros((h, w, 6), np.float64)
    ys, xs = np.mgrid[y0:y1, x0:x1] + 0.5
    for (ax, ay, aa), (bx, by, ba), (cx, cy, ca) in tris:
        den = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy)
        if abs(den) < 1e-9:
            continue
        l0 = ((by - cy) * (xs - cx) + (cx - bx) * (ys - cy)) / den
        l1 = ((cy - ay) * (xs - cx) + (ax - cx) * (ys - cy)) / den
        l2 = 1 - l0 - l1
        inside = (l0 >= 0) & (l1 >= 0) & (l2 >= 0)
        if not inside.any():
            continue
        attr = l0[..., None] * np.array(aa) + l1[..., None] * np.array(ba) + l2[..., None] * np.array(ca)
        cov |= inside
        val[inside] = attr[inside]
    return cov, val


def compare(snapshot):
    a, b = triangles(kicks(snapshot, False)), triangles(kicks(snapshot, True))
    pts = [v for t in a + b for v in t]
    if not pts:
        return None
    box = (int(min(p[0] for p in pts)) - 1, int(min(p[1] for p in pts)) - 1,
           int(max(p[0] for p in pts)) + 2, int(max(p[1] for p in pts)) + 2)
    ca, va = raster(a, box)
    cb, vb = raster(b, box)
    both = ca & cb
    diff = np.abs(va - vb)[both]
    colour = diff[:, :4].max(axis=1) if len(diff) else np.zeros(0)
    return dict(vu_tris=len(a), native_tris=len(b), vu_pixels=int(ca.sum()), only_vu=int((ca & ~cb).sum()),
                only_native=int((cb & ~ca).sum()), colour_over_2=int((colour > 2).sum()),
                max_colour=float(colour.max()) if len(colour) else 0.0)


def main():
    worst_ok = True
    for path in sys.argv[1:]:
        r = compare(path)
        if r is None:
            continue
        frac = (r['only_vu'] + r['only_native']) / max(1, r['vu_pixels'])
        print(f"{os.path.basename(path)}: triangles vu {r['vu_tris']} native {r['native_tris']}, {r['vu_pixels']} px, "
              f"only vu {r['only_vu']}, only native {r['only_native']} ({100 * frac:.2f} %), "
              f"colour > 2: {r['colour_over_2']} px (max {r['max_colour']:.1f})")
        worst_ok &= frac < 0.01
    return 0 if worst_ok else 1


if __name__ == '__main__':
    sys.exit(main())
