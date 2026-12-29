#!/usr/bin/env python3
"""
repair_rsv_iso.py — Fix the two RSV writer bugs inside an already-built ISO.

Bugs (rsv_tool.RSVFile.save before 2026-10-21):
  1. the frame offset table was not padded to 16 bytes: with 405 frames (pics001.rsv)
     every frame lands 12 bytes off the 16-byte grid the game assumes
     ((nframes*4 + 0x2F) & ~0xF, RSV_OnHeaderLoaded 0x2A63A0)
     -> every picture question freezes on a black jumbotron;
  2. header byte 0x1C (flags, 1 in every original file) was rewritten as 0.

Every .rsv of the media PAK (VIDFRA.PAK on SCES-55386) is re-saved with the fixed writer, padded back with zeros to
its PAK entry size (the game ignores bytes after data_size), CRC32 updated in the local
and central ZIP headers, and the PAK rewritten in place in a copy of the ISO.

Usage: python3 repair_rsv_iso.py IN.iso OUT.iso
"""
import io
import os
import shutil
import struct
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..'))
sys.path.insert(0, HERE)
import rsv_tool as R                # noqa: E402
import buzz_iso_audit as A          # noqa: E402

T = A.T


def zip_entries(pak):
    """name -> (local header offset, data offset, size, central dir record offset)."""
    eocd = pak.rfind(b'PK\x05\x06')
    n, cd_size, cd_off = struct.unpack_from('<HII', pak, eocd + 10)
    out, p = {}, cd_off
    for _ in range(n):
        assert pak[p:p + 4] == b'PK\x01\x02'
        method = struct.unpack_from('<H', pak, p + 10)[0]
        csize, usize = struct.unpack_from('<II', pak, p + 20)
        nl, el, cl = struct.unpack_from('<HHH', pak, p + 28)
        lho = struct.unpack_from('<I', pak, p + 42)[0]
        name = pak[p + 46:p + 46 + nl].decode('latin1')
        lnl, lel = struct.unpack_from('<HH', pak, lho + 26)
        out[name] = (lho, lho + 30 + lnl + lel, usize, p, method)
        p += 46 + nl + el + cl
    return out


def needs_fix(b):
    nf = struct.unpack_from('<I', b, 12)[0]
    first = struct.unpack_from('<I', b, 0x20)[0]
    return first != ((nf * 4 + 0x2F) & ~0xF) or b[0x1C] != 1


def main():
    src, dst = sys.argv[1], sys.argv[2]
    with open(src, 'rb') as f:
        lba, size, _ = T.iso_find(f, T.E.detect(src).pak('media'))
        f.seek(lba * T.SECTOR)
        pak = bytearray(f.read(size))
    entries = zip_entries(pak)
    fixed = []
    with tempfile.TemporaryDirectory() as tmp:
        for name, (lho, data, usize, cdp, method) in entries.items():
            if not name.lower().endswith('.rsv') or usize == 0:
                continue
            assert method == 0, f'{name} is compressed'
            b = bytes(pak[data:data + usize])
            if not needs_fix(b):
                continue
            ip, op = os.path.join(tmp, 'in.rsv'), os.path.join(tmp, 'out.rsv')
            open(ip, 'wb').write(b)
            r = R.RSVFile(ip)
            if r.reserved[8] != 1:
                r.reserved = r.reserved[:8] + b'\x01' + r.reserved[9:]
            r.save(op)
            nb = open(op, 'rb').read()
            if len(nb) > usize:
                raise SystemExit(f'{name}: repaired file ({len(nb)}) larger than PAK slot ({usize})')
            nb += b'\x00' * (usize - len(nb))
            crc = zlib.crc32(nb)
            pak[data:data + usize] = nb
            struct.pack_into('<I', pak, lho + 14, crc)
            struct.pack_into('<I', pak, cdp + 16, crc)
            fixed.append(name)
    if not fixed:
        print('nothing to fix')
        return
    print('copying ISO ...')
    shutil.copyfile(src, dst)
    with open(dst, 'r+b') as f:
        f.seek(lba * T.SECTOR)
        f.write(pak)
    print('fixed:', ', '.join(fixed), '->', dst)


if __name__ == '__main__':
    main()
