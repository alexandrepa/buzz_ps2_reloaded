#!/usr/bin/env python3
"""
make_round_test_iso.py — Test ISO where some round packs are replaced by another pack.

Copies the five files (.qak .hdr .hst .str .adt) of SRC pack over each DST pack inside
rounds PAK (edition of the ISO), so that any round drawing a DST subject actually plays SRC's questions.
Optionally takes the files of a pack from another ISO (--src-iso), e.g. the original disc,
to bisect which part of a modded pack causes a problem.

Usage:
  python3 make_round_test_iso.py IN.iso OUT.iso --src p0001s11_pointstealer \\
      --dst p0001s9_pointstealer,p0001s10_pointstealer,p0001s12_pointstealer [--src-iso OTHER.iso]
      [--src-ext qak,hdr,hst]   (only these extensions come from SRC; others stay from DST)
"""
import argparse
import io
import os
import shutil
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'analysis'))
import buzz_iso_audit as A      # noqa: E402

T = A.T
EXTS = ('qak', 'hdr', 'hst', 'str', 'adt')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src_iso_in')
    ap.add_argument('out_iso')
    ap.add_argument('--src', required=True)
    ap.add_argument('--dst', required=True)
    ap.add_argument('--src-iso', default=None, help='take SRC files from this ISO instead')
    ap.add_argument('--src-ext', default=','.join(EXTS))
    a = ap.parse_args()

    edition = T.E.detect(a.src_iso_in)
    PREFIX = edition.rounds_prefix
    with open(a.src_iso_in, 'rb') as f:
        lba, size, recoff = T.iso_find(f, edition.pak('rounds'))
        f.seek(lba * T.SECTOR)
        pak = f.read(size)
    entries, contents, pad_cd = T.parse_pak(pak)
    donor = contents
    if a.src_iso:
        donor = T.parse_pak(A.Iso(a.src_iso).raw('rounds'))[1]
    exts = a.src_ext.split(',')
    for dst in a.dst.split(','):
        for ext in exts:
            contents[f'{PREFIX}{dst}.{ext}'] = donor[f'{PREFIX}{a.src}.{ext}']
        print(f'{dst} <- {a.src} ({",".join(exts)})' + (f' from {a.src_iso}' if a.src_iso else ''))
    blob = T.build_pak(entries, lambda n: contents[n], pad_cd)

    shutil.copyfile(a.src_iso_in, a.out_iso)
    with open(a.out_iso, 'r+b') as f:
        old_sectors = (size + T.SECTOR - 1) // T.SECTOR
        new_sectors = (len(blob) + T.SECTOR - 1) // T.SECTOR
        if new_sectors <= old_sectors:
            new_lba = lba
            f.seek(lba * T.SECTOR)
            f.write(blob + b'\x00' * (old_sectors * T.SECTOR - len(blob)))
        else:                                   # relocate to the end of the image
            new_lba = (os.path.getsize(a.out_iso) + T.SECTOR - 1) // T.SECTOR
            f.seek(new_lba * T.SECTOR)
            f.write(blob + b'\x00' * ((-len(blob)) % T.SECTOR))
            print(f'{edition.key("rounds")} grew, relocated to LBA {new_lba}')
        f.seek(recoff + 2)
        f.write(struct.pack('<I', new_lba) + struct.pack('>I', new_lba))
        f.seek(recoff + 10)
        f.write(struct.pack('<I', len(blob)) + struct.pack('>I', len(blob)))
    print('wrote', a.out_iso)


if __name__ == '__main__':
    main()
