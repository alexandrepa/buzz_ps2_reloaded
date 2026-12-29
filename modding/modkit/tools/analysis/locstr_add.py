#!/usr/bin/env python3
"""
locstr_add.py — Add or change named strings in the "default" string table of the rounds PAK
(FRA/FRAROUND.PAK BOB/SK_FRA/Rounds/FRA/default.* on SCES-55386; path: edition `string_table`).

The game resolves a text key (e.g. 'ChannelNameKnowledge', 'SUBJECT_P52PEOPLEEVENTS') through
default.ndx: one text line per key, "<signed hash> <1-based block number>\\r\\n" (UTF-8 BOM).
Hash (verified in SCES_553.86: Text.GetTextFromNamedString -> FUN_002c3c70 -> HashString64
0x127E68 -> FUN_0023b1c8): standard CRC-32 table, init 0xFFFFFFFF, final XOR 0xFABCDEF7,
case-sensitive, i.e.  key_hash(k) = zlib.crc32(k) ^ 0x05432108.

New keys get a new block appended to default.str/.hdr/.hst; existing keys get their block
text replaced. Usage (library): files = set_strings(files, {'ChannelNameQuiz': 'CHAÎNE BEST OF'})
"""
import os
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import buzz_iso_audit as A      # noqa: E402

C = A.C


def key_hash(key):
    return (zlib.crc32(key.encode('latin1')) ^ 0x05432108) & 0xFFFFFFFF


def signed(h):
    return h - (1 << 32) if h & 0x80000000 else h


def parse_ndx(data):
    out = []
    for line in data.decode('utf-8-sig').split('\r\n'):
        if line.strip():
            h, blk = line.split()
            out.append((int(h) & 0xFFFFFFFF, int(blk)))
    return out


def build_ndx(entries):
    return b'\xef\xbb\xbf' + ''.join(f'{signed(h)} {b}\r\n' for h, b in entries).encode('utf-8')


def set_strings(files, strings):
    """files: {'str','hdr','hst','ndx'} bytes of the DEFAULT table. Returns the new files."""
    nb, ent = C.parse_hdr(files['hdr'])
    texts = [''.join(map(chr, b)) for b in C.decode_hst(files['hst'], ent, nb)]
    ndx = parse_ndx(files['ndx'])
    by_hash = dict(ndx)
    for key, text in strings.items():
        h = key_hash(key)
        if h in by_hash:
            texts[by_hash[h] - 1] = text
        else:
            texts.append(text)
            ndx.append((h, len(texts)))
            by_hash[h] = len(texts)
    blocks = [[ord(c) for c in t] for t in texts]
    hdr, e2 = C.build_hdr(blocks)
    bom = b'\xff\xfe' if files['str'][:2] == b'\xff\xfe' else b''     # default.str keeps its UTF-16 BOM
    return {'str': bom + C.build_str(texts), 'hdr': hdr, 'hst': C.build_hst(blocks, e2), 'ndx': build_ndx(ndx)}


def lookup(files, key):
    nb, ent = C.parse_hdr(files['hdr'])
    blk = dict(parse_ndx(files['ndx'])).get(key_hash(key))
    if blk is None:
        return None
    return ''.join(map(chr, C.decode_hst(files['hst'], ent, nb)[blk - 1]))


if __name__ == '__main__':
    iso = A.Iso(sys.argv[1])
    fr = iso.files('rounds')
    files = {e: fr[f'{iso.edition.string_table}.{e}'] for e in ('str', 'hdr', 'hst', 'ndx')}
    for k in sys.argv[2:]:
        print(k, '->', repr(lookup(files, k)))
