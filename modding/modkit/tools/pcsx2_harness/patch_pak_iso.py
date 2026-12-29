#!/usr/bin/env python3
"""
patch_pak_iso.py — Replace files inside any PAK of an ISO (copy), e.g. a script in SCRIPTS.PAK.

The PAK is rebuilt byte-exactly with buzz_iso_tool (stored entries), written back in place if
it still fits its extent, otherwise relocated to the end of the image (ISO9660 record updated).

Usage: python3 patch_pak_iso.py IN.iso OUT.iso --pak SCRIPTS.PAK \\
           --replace Scripts/GameSetup.clu=/path/GameSetup.lua [--replace NAME=FILE ...]
"""
import argparse
import os
import shutil
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'analysis'))
import buzz_iso_audit as A      # noqa: E402

T = A.T


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--pak', required=True, help='ISO path of the PAK, e.g. SCRIPTS.PAK')
    ap.add_argument('--replace', action='append', required=True, metavar='NAME=FILE')
    a = ap.parse_args()
    with open(a.src, 'rb') as f:
        lba, size, recoff = T.iso_find(f, a.pak)
        f.seek(lba * T.SECTOR)
        pak = f.read(size)
    entries, contents, pad_cd = T.parse_pak(pak)
    for r in a.replace:
        name, path = r.split('=', 1)
        if name not in contents:
            raise SystemExit(f'{name} not in {a.pak}')
        contents[name] = open(path, 'rb').read()
        print(f'{a.pak}:{name} <- {path} ({len(contents[name])} bytes)')
    blob = T.build_pak(entries, lambda n: contents[n], pad_cd)
    shutil.copyfile(a.src, a.dst)
    with open(a.dst, 'r+b') as f:
        old_sectors = (size + T.SECTOR - 1) // T.SECTOR
        if (len(blob) + T.SECTOR - 1) // T.SECTOR <= old_sectors:
            new_lba = lba
            f.seek(lba * T.SECTOR)
            f.write(blob + b'\x00' * (old_sectors * T.SECTOR - len(blob)))
        else:
            new_lba = (os.path.getsize(a.dst) + T.SECTOR - 1) // T.SECTOR
            f.seek(new_lba * T.SECTOR)
            f.write(blob + b'\x00' * ((-len(blob)) % T.SECTOR))
            print(f'{a.pak} grew, relocated to LBA {new_lba}')
        f.seek(recoff + 2)
        f.write(struct.pack('<I', new_lba) + struct.pack('>I', new_lba))
        f.seek(recoff + 10)
        f.write(struct.pack('<I', len(blob)) + struct.pack('>I', len(blob)))
    print('wrote', a.dst)


if __name__ == '__main__':
    main()
