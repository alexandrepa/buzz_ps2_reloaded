"""Unit tests for the FRAROUND localized name-table codec (no ISO required).

A byte-exact test against the shipped ``default.str/.hdr/.hst`` runs only when
``BUZZ_TEST_LOC_DIR`` points at an extracted ``.../Rounds/FRA`` directory.
"""
import os
import struct

import pytest

from buzz_repack.core.codec import locstr
from buzz_repack.core import subjects

LOC_DIR = os.environ.get("BUZZ_TEST_LOC_DIR")


def _decode(hdr: bytes, hst: bytes) -> list[str]:
    """Reference decoder (byte-aligned per block) — mirrors the game engine."""
    assert hdr[:2] == b"\x00\xff"
    nb = struct.unpack(">I", hdr[2:6])[0]
    off, ents = 10, []
    while hdr[off:off + 2] != b"\x00\xfe":
        sym = struct.unpack("<H", hdr[off:off + 2])[0]
        freq = struct.unpack(">I", hdr[off + 2:off + 6])[0]
        ents.append((sym, freq))
        off += 6
    codes, _ = locstr._huffman_codes(dict(ents))
    inv = {v: k for k, v in codes.items()}
    out, cur, acc = [], [], ""
    for byte in hst:
        flush = False
        for bit in range(7, -1, -1):
            acc += str((byte >> bit) & 1)
            if acc in inv:
                sym = inv[acc]
                acc = ""
                if sym == locstr.END_OF_BLOCK:
                    out.append("".join(chr(c) for c in cur))
                    cur, flush = [], True
                    break
                cur.append(sym)
        if flush:
            acc = ""   # discard byte-alignment padding bits
    assert len(out) == nb
    return out


def test_str_roundtrip():
    blocks = ["MUSIQUE", "CLASSIQUES DU ROCK", "ÉVÈNEMENTS", "POT-POURRI\\NSPORT"]
    assert locstr.read_str(locstr.write_str(blocks)) == blocks


def test_hdr_hst_decode_roundtrip():
    blocks = ["MUSIQUE", "CLASSIQUES DU ROCK", "ÉVÈNEMENTS",
              "POT-POURRI\\NSPORT", "SPORTS MÉCANIQUES", "JEUX & JOUETS"]
    hdr, hst = locstr.build_hdr_hst(blocks)
    assert hdr[:2] == b"\x00\xff"
    assert struct.unpack(">I", hdr[2:6])[0] == len(blocks)
    assert _decode(hdr, hst) == blocks


def test_rename_changes_only_target_block():
    blocks = ["A", "CLASSIQUES DU ROCK", "C", "SPORT"]
    blocks[1] = "LÉGENDES DU ROCK 2026"
    hdr, hst = locstr.build_hdr_hst(blocks)
    assert _decode(hdr, hst) == blocks


def test_name_block_maps_are_complete_and_unique():
    assert set(subjects.THEME_BLOCK) == set(range(1, 21))
    assert len(subjects.CATEGORY_BLOCK) == 5
    assert len(subjects.CATEGORY_BLOCK_SHORT) == 5
    all_blocks = (list(subjects.THEME_BLOCK.values())
                  + list(subjects.CATEGORY_BLOCK.values())
                  + list(subjects.CATEGORY_BLOCK_SHORT.values()))
    assert len(all_blocks) == len(set(all_blocks))   # no overlaps
    assert subjects.name_blocks() == set(all_blocks)


@pytest.mark.skipif(not LOC_DIR, reason="set BUZZ_TEST_LOC_DIR to run")
def test_byte_exact_against_shipped_table():
    with open(os.path.join(LOC_DIR, "default.str"), "rb") as fh:
        data = fh.read()
    blocks = locstr.read_str(data)
    assert locstr.write_str(blocks) == data
    hdr, hst = locstr.build_hdr_hst(blocks)
    with open(os.path.join(LOC_DIR, "default.hdr"), "rb") as fh:
        assert hdr == fh.read()
    with open(os.path.join(LOC_DIR, "default.hst"), "rb") as fh:
        assert hst == fh.read()
