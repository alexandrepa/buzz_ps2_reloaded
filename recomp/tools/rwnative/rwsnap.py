"""Helpers to read a VU1 snapshot (vu1_snap_*.bin) of a RenderWare PDS batch: inputs, constants and GIF output."""
import struct


class Snap:
    def __init__(self, path):
        b = open(path, 'rb').read()
        h = struct.unpack_from('<8I', b, 0)
        cs, ds, ss = h[1], h[2], h[7]
        self.code = b[32:32 + cs]
        self.before = b[32 + cs:32 + cs + ds]
        self.after = b[32 + cs + ds + ss + 8:32 + cs + ds + ss + 8 + ds]
        self.top, self.itop = h[4], h[5]

    def qf(self, i, after=False):
        return struct.unpack_from('<4f', self.after if after else self.before, i * 16)

    def qi(self, i, after=False, signed=False):
        return struct.unpack_from('<4i' if signed else '<4I', self.after if after else self.before, i * 16)

    def inputs(self):
        """Vertices of the batch: xyz, uv, rgba (ints), normal (signed ints), as uploaded (before the program)."""
        out = []
        for v in range(self.itop):
            q = self.top + 4 * v
            out.append(dict(xyz=self.qf(q)[:3], uv=self.qf(q + 1)[:2], rgba=self.qi(q + 2), n=self.qi(q + 3, signed=True)[:3]))
        return out

    def output(self, base=None):
        """GIF packet written by the batch (PACKED ST/RGBAQ/XYZF2 per vertex)."""
        for b in ([base] if base is not None else [0x2fc, 0x228]):
            if self.before[b * 16:b * 16 + 16] != self.after[b * 16:b * 16 + 16] or base is not None:
                tag = self.qi(b, True)
                nloop = tag[0] & 0x7fff
                verts = []
                for v in range(min(nloop, (1024 - b - 1) // 3)):
                    s = self.qf(b + 1 + 3 * v, True)
                    c = self.qi(b + 2 + 3 * v, True)
                    x = self.qi(b + 3 + 3 * v, True)
                    verts.append(dict(s=s[0], t=s[1], q=s[2], rgba=c, x=x[0] / 16.0, y=x[1] / 16.0, z=x[2], adc=(x[3] >> 15) & 1, w=x[3]))
                return b, tag, verts
        return None, None, []
