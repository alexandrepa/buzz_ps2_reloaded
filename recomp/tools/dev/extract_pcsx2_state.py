#!/usr/bin/env python3
"""Extract GS.bin (or another member) from a PCSX2 state, including ZIP/Zstd states."""
import argparse
import ctypes
from pathlib import Path
import struct
import zipfile


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('state', type=Path)
    ap.add_argument('output', type=Path)
    ap.add_argument('--member', default='GS.bin')
    args = ap.parse_args()
    with zipfile.ZipFile(args.state) as archive:
        info = archive.getinfo(args.member)
        try:
            data = archive.read(args.member)
        except NotImplementedError:
            if info.compress_type not in (20, 93):
                raise
            raw = args.state.read_bytes()
            local = struct.unpack_from('<IHHHHHIIIHH', raw, info.header_offset)
            start = info.header_offset + 30 + local[-2] + local[-1]
            compressed = raw[start:start + info.compress_size]
            lib = ctypes.CDLL('libzstd.so.1')
            lib.ZSTD_decompress.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
            lib.ZSTD_decompress.restype = ctypes.c_size_t
            output = ctypes.create_string_buffer(info.file_size)
            size = lib.ZSTD_decompress(output, len(output), compressed, len(compressed))
            if size != info.file_size:
                raise ValueError(f'Zstd decompression failed: {size}')
            data = output.raw
    args.output.write_bytes(data)
    print(f'{args.member}: {len(data)} bytes -> {args.output}')


if __name__ == '__main__':
    main()
