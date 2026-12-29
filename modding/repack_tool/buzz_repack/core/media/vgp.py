"""Correct VGP (Sony VAG ADPCM) packing for FRASPEAK voiceovers.

The vendored ``audio_to_vgp.blocks_to_vgp`` zeroes each sector's 32-byte
trailer. Real FRASPEAK files store decoder state there, and the game re-seeds
the ADPCM history **per sector** from it — so a zeroed trailer makes every
sector after the first decode from wrong history (garbled, "sped-up" noise).

Per 2336-byte sector (mono FRASPEAK), reverse-engineered from originals:

==============  ====================================================
offset          meaning
==============  ====================================================
[0:2304]        144 VAG ADPCM blocks (the audio)
[2304:2306]     hist1 (s[n-1]) at the START of this sector, int16 LE
[2306:2308]     hist2 (s[n-2]) at the START of this sector, int16 LE
[2308:2332]     zero
[2332:2334]     valid sample count in the last sector (else 0), int16 LE
[2334:2336]     constant marker 0x16 0x01
==============  ====================================================

Verified: seeding a sector's decode with its stored history reproduces
continuous decoding (mean abs error 0.1), and our packer reproduces an
original's per-sector history within float-rounding.
"""
from __future__ import annotations

import struct

from .. import native

AUDIO_PER_SECTOR = 2304
BLOCKS_PER_SECTOR = 144          # 2304 / 16
SAMPLES_PER_BLOCK = 28
SECTOR_SAMPLES = BLOCKS_PER_SECTOR * SAMPLES_PER_BLOCK   # 4032
VOICE_MARKER = b"\x16\x01"


def _c16(x: float) -> int:
    return max(-32768, min(32767, int(round(x))))


def _decode_block_state(block: bytes, h1: float, h2: float,
                        coef) -> tuple[float, float]:
    """Advance ADPCM history by decoding one 16-byte block (state only)."""
    shift = block[0] & 0x0F
    c1, c2 = coef[min((block[0] >> 4) & 0x0F, len(coef) - 1)]
    for i in range(2, 16):
        b = block[i]
        for n in range(2):
            nib = (b & 0xF) if n == 0 else ((b >> 4) & 0xF)
            if nib >= 8:
                nib -= 16
            s = float(nib << (12 - shift)) if shift <= 12 else \
                float(nib >> (shift - 12))
            s = s + h1 * c1 + h2 * c2
            h2, h1 = h1, s
    return h1, h2


def pack_vgp_mono(blocks: list[bytes], real_samples: int, coef) -> bytes:
    """Pack mono VAG blocks into FRASPEAK sector format with state trailers."""
    out = bytearray()
    h1 = h2 = 0.0
    nsec = (len(blocks) + BLOCKS_PER_SECTOR - 1) // BLOCKS_PER_SECTOR
    for s in range(nsec):
        sec_blocks = blocks[s * BLOCKS_PER_SECTOR:(s + 1) * BLOCKS_PER_SECTOR]
        start_h1, start_h2 = h1, h2
        audio = b"".join(sec_blocks)
        if len(audio) < AUDIO_PER_SECTOR:
            audio += b"\x00" * (AUDIO_PER_SECTOR - len(audio))
        trailer = bytearray(32)
        struct.pack_into("<hh", trailer, 0, _c16(start_h1), _c16(start_h2))
        if s == nsec - 1:
            valid = max(0, min(SECTOR_SAMPLES,
                               real_samples - (nsec - 1) * SECTOR_SAMPLES))
            struct.pack_into("<H", trailer, 28, valid)
        trailer[30:32] = VOICE_MARKER
        out += audio + bytes(trailer)
        for b in sec_blocks:
            h1, h2 = _decode_block_state(b, h1, h2, coef)
    return bytes(out)


def encode_vag_blocks_fast(samples, coef) -> list[bytes]:
    """Vectorised VAG ADPCM block encoder (same closed-loop search as the
    vendored one, but numpy-vectorised over the 5x13 filter/shift combos —
    ~30x faster, which matters for bulk voiceover jobs).
    """
    import numpy as np

    SPB = 28
    rem = len(samples) % SPB
    if rem:
        samples = list(samples) + [0] * (SPB - rem)
    src = np.asarray(samples, dtype=np.float64)
    nblk = len(src) // SPB
    src = src.reshape(nblk, SPB)

    NF = len(coef)              # 5 filters
    shifts = np.arange(13)      # 0..12
    NS = len(shifts)
    NC = NF * NS                # 65 combos
    c1 = np.array([coef[f][0] for f in range(NF)])
    c2 = np.array([coef[f][1] for f in range(NF)])
    # per-combo coefficients/scale, shape (NC,)
    cc1 = np.repeat(c1, NS)
    cc2 = np.repeat(c2, NS)
    fidx = np.repeat(np.arange(NF), NS)
    sidx = np.tile(shifts, NF)
    scale = (1 << (12 - sidx)).astype(np.float64)

    out_blocks = []
    h1s = h2s = 0.0
    for b in range(nblk):
        h1 = np.full(NC, h1s)
        h2 = np.full(NC, h2s)
        nibbles = np.zeros((NC, SPB), dtype=np.int64)
        err = np.zeros(NC)
        s_block = src[b]
        for i in range(SPB):
            pred = h1 * cc1 + h2 * cc2
            raw = (s_block[i] - pred) / scale
            nib = np.clip(np.round(raw), -8, 7)
            nibbles[:, i] = nib.astype(np.int64)
            recon = nib * scale + pred
            err += (s_block[i] - recon) ** 2
            h2 = h1
            h1 = recon
        best = int(np.argmin(err))
        block = bytearray(16)
        block[0] = (int(fidx[best]) << 4) | int(sidx[best])
        block[1] = 0x00
        nb = nibbles[best]
        for j in range(14):
            lo = int(nb[2 * j]) & 0xF
            hi = int(nb[2 * j + 1]) & 0xF
            block[2 + j] = (hi << 4) | lo
        out_blocks.append(bytes(block))
        h1s = float(h1[best])
        h2s = float(h2[best])
    return out_blocks


def encode_pcm_to_vgp_mono(samples) -> bytes:
    """Encode mono int16 PCM to a game-correct FRASPEAK VGP."""
    a2v = native.load_media()["audio_to_vgp"]
    blocks = encode_vag_blocks_fast(samples, a2v.VAG_COEF)
    return pack_vgp_mono(blocks, len(samples), a2v.VAG_COEF)
