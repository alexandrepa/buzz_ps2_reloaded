#!/usr/bin/env python3
"""
make_image_test_iso.py — Test ISO where every picture question shows chosen pics001 frames.

Rewrites the frame index (QAK Section 0, +0x0A) of every picture resource (type 3) of the
selected round packs so they cycle through FRAMES, then patches the rounds PAK in place in a
copy of the ISO (same entry sizes, CRC32 updated). Question texts no longer match the
pictures: this ISO only checks that the frames decode and display in-game.

Usage: python3 make_image_test_iso.py IN.iso OUT.iso --frames 115,118,125,129,147
           [--packs s9_,s10_,s11_,s12_] [--rounds fastestfinger,pointbuilder,highstakes]
"""
import argparse
import os
import shutil
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'analysis'))
import buzz_iso_audit as A                  # noqa: E402
from repair_rsv_iso import zip_entries      # noqa: E402

C, T = A.C, A.T


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--frames', required=True)
    ap.add_argument('--packs', default='s9_,s10_,s11_,s12_')
    ap.add_argument('--rounds', default='fastestfinger,pointbuilder,highstakes')
    a = ap.parse_args()
    frames = [int(x) for x in a.frames.split(',')]
    packs, rounds = a.packs.split(','), a.rounds.split(',')

    with open(a.src, 'rb') as f:
        lba, size, _ = T.iso_find(f, T.E.detect(a.src).pak('rounds'))
        f.seek(lba * T.SECTOR)
        pak = bytearray(f.read(size))
    k = 0
    for name, (lho, data, usize, cdp, method) in zip_entries(pak).items():
        base = name.rsplit('/', 1)[-1]
        if not base.endswith('.qak') or not any(p in base for p in packs) \
                or not any(base.endswith(r + '.qak') for r in rounds):
            continue
        q = bytes(pak[data:data + usize])
        ptr, cnt, _ = struct.unpack_from('<IHH', q, 0x17C)      # section 0 index entry
        n = 0
        for i in range(cnt):
            off = data + ptr + i * 16
            if pak[off + 0x0C] == 3:                               # picture resource
                struct.pack_into('<H', pak, off + 0x0A, frames[k % len(frames)])
                k += 1
                n += 1
        crc = zlib.crc32(bytes(pak[data:data + usize]))
        struct.pack_into('<I', pak, lho + 14, crc)
        struct.pack_into('<I', pak, cdp + 16, crc)
        print(f'{base}: {n} picture resources -> frames {frames}')
    shutil.copyfile(a.src, a.dst)
    with open(a.dst, 'r+b') as f:
        f.seek(lba * T.SECTOR)
        f.write(pak)
    print('wrote', a.dst)


if __name__ == '__main__':
    main()
