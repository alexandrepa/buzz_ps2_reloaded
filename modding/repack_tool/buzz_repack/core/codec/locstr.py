"""Codec for the FRAROUND localized string table (``default.str/.hdr/.hst``).

This is the table the game looks up channel (category) and subject (theme)
display names from, via ``default.ndx`` (hash -> block number). Renaming an
existing theme/category therefore means changing the *content* of an existing
block while keeping the block count/order — so ``default.ndx`` is untouched and
only ``default.str`` (the plaintext) and its Huffman pair ``default.hdr`` /
``default.hst`` need rebuilding.

Layout (reverse-engineered, verified byte-exact against SCES-55386):

* **default.str** — UTF-16 LE, ``FF FE`` BOM, blocks separated by ``\\r\\n``;
  the trailing ``\\r\\n`` yields an empty final element that is *not* a block.
* **default.hdr** — ``00 FF`` | num_blocks (BE u32) | uncompressed_size (BE u32,
  = total UTF-16 code units across all blocks + num_blocks) | N×(symbol LE u16,
  freq BE u32) sorted by ``(freq asc, symbol asc)`` | ``00 FE``. The end-of-block
  symbol ``0xFEFE`` has frequency = num_blocks.
* **default.hst** — Huffman bitstream, MSB-first per byte; each block is the
  Huffman codes of its UTF-16 code units followed by the code for ``0xFEFE``,
  then zero-padded to a byte boundary.

The Huffman tree uses the **two-queue** construction (one queue of leaves sorted
by ``(freq, symbol)``, one of internal nodes) — *not* a generic heap, whose
unstable tie-breaking produces a different (in-game corrupt) tree. Feeding the
original ``default.str`` back through :func:`build_hdr_hst` reproduces the
shipped ``default.hdr`` and ``default.hst`` exactly.
"""
from __future__ import annotations

import struct

END_OF_BLOCK = 0xFEFE
_BOM = "﻿"


def read_str(data: bytes) -> list[str]:
    """Decode ``default.str`` into its list of text blocks (BOM stripped)."""
    txt = data.decode("utf-16-le")
    if txt.startswith(_BOM):
        txt = txt[1:]
    lines = txt.split("\r\n")
    # the file's trailing \r\n leaves an empty element that is not a block
    if lines and lines[-1] == "":
        lines.pop()
    return lines


def write_str(blocks: list[str]) -> bytes:
    """Encode text blocks back into ``default.str`` bytes (BOM + trailing CRLF)."""
    txt = _BOM + "\r\n".join(blocks) + "\r\n"
    return txt.encode("utf-16-le")


def _huffman_codes(freqs: dict[int, int]) -> tuple[dict[int, str], list[tuple[int, int]]]:
    """Two-queue Huffman. Returns (symbol->bitstring, symbols sorted for HDR)."""
    leaves = sorted(freqs.items(), key=lambda kv: (kv[1], kv[0]))
    # nodes are dicts: leaf={'sym','freq'}, internal={'freq','l','r'}
    q1 = [{"sym": s, "freq": f} for s, f in leaves]
    q2: list[dict] = []

    def pop_min() -> dict:
        if not q2:
            return q1.pop(0)
        if not q1:
            return q2.pop(0)
        return q1.pop(0) if q1[0]["freq"] <= q2[0]["freq"] else q2.pop(0)

    if len(q1) == 1:
        root = q1[0]
    else:
        while len(q1) + len(q2) > 1:
            a, b = pop_min(), pop_min()
            q2.append({"freq": a["freq"] + b["freq"], "l": a, "r": b})
        root = q2[0]

    codes: dict[int, str] = {}

    def walk(node: dict, prefix: str) -> None:
        if "sym" in node:
            codes[node["sym"]] = prefix or "0"   # single-symbol edge case
            return
        walk(node["l"], prefix + "0")
        walk(node["r"], prefix + "1")

    walk(root, "")
    return codes, leaves


def build_hdr_hst(blocks: list[str]) -> tuple[bytes, bytes]:
    """Rebuild ``(default.hdr, default.hst)`` from the plaintext blocks."""
    symbols = [[ord(c) for c in b] for b in blocks]
    nb = len(symbols)

    freqs: dict[int, int] = {}
    for blk in symbols:
        for s in blk:
            freqs[s] = freqs.get(s, 0) + 1
    freqs[END_OF_BLOCK] = nb

    codes, leaves = _huffman_codes(freqs)

    hdr = bytearray(b"\x00\xff")
    hdr += struct.pack(">I", nb)
    total_units = sum(len(b) for b in symbols) + nb
    hdr += struct.pack(">I", total_units)
    for sym, freq in leaves:
        hdr += struct.pack("<H", sym) + struct.pack(">I", freq)
    hdr += b"\x00\xfe"

    hst = bytearray()
    for blk in symbols:
        bits = "".join(codes[s] for s in blk) + codes[END_OF_BLOCK]
        if len(bits) % 8:
            bits += "0" * (8 - len(bits) % 8)
        for i in range(0, len(bits), 8):
            hst.append(int(bits[i:i + 8], 2))

    return bytes(hdr), bytes(hst)
