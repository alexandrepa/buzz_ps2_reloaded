#!/usr/bin/env python3
"""
Audio to VGP Encoder — Convert any audio file to Buzz! PS2 VGP format.

VGP files use Sony VAG ADPCM audio in CD-ROM Mode 2 sectors:
  - 2336-byte sectors: 2304 bytes audio data + 32 bytes EDC (zeroed)
  - Audio = Sony VAG ADPCM, 22050 Hz, mono
  - 16-byte ADPCM blocks, 28 samples each
  - 5-predictor filter (indices 0–4)

Usage:
    python3 audio_to_vgp.py <input_audio> <output.vgp> [options]
    python3 audio_to_vgp.py nirvana.mp4 nirvana_audio.vgp
    python3 audio_to_vgp.py nirvana.mp4 nirvana_audio.vgp --duration 15
    python3 audio_to_vgp.py nirvana.mp4 nirvana_audio.vgp --add-to SONGCLIP.PAK --pak-name Sound/1000758.vgp
"""

import argparse
import os
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path


# Sony VAG ADPCM filter coefficients (same as in vgp_to_mp3.py)
VAG_COEF = [
    (0.0,       0.0),
    (60/64,     0.0),
    (115/64,   -52/64),
    (98/64,    -55/64),
    (122/64,   -60/64),
]

SECTOR_SIZE    = 2336
AUDIO_PER_SECTOR = 2304   # 144 blocks × 16 bytes
BLOCK_SIZE     = 16
SAMPLES_PER_BLOCK = 28    # 14 bytes × 2 nibbles each
SAMPLE_RATE    = 22050

# VAG block flags
FLAG_NORMAL    = 0x00
FLAG_END       = 0x07     # end-of-stream


def encode_vag_block(samples28, hist1, hist2, flags=FLAG_NORMAL):
    """
    Encode 28 PCM samples (int16) into a 16-byte Sony VAG ADPCM block.

    Tries all 5 predictors × 13 shifts (0–12) and picks the combination
    that minimises total squared reconstruction error.

    Returns:
        (block_bytes: bytes, new_hist1: float, new_hist2: float)
    """
    best_error   = float('inf')
    best_predict = 0
    best_shift   = 0
    best_nibbles = [0] * 28
    best_h1      = hist1
    best_h2      = hist2

    for predict in range(5):
        c1, c2 = VAG_COEF[predict]
        for shift in range(13):   # shifts 0–12
            scale = float(1 << (12 - shift))  # 2^(12-shift)
            h1, h2 = hist1, hist2
            nibbles     = []
            total_error = 0.0

            for s in samples28:
                pred      = h1 * c1 + h2 * c2
                residual  = s - pred
                # Quantize to signed 4-bit nibble
                raw        = residual / scale
                nibble     = int(raw + (0.5 if raw >= 0 else -0.5))
                nibble     = max(-8, min(7, nibble))
                nibbles.append(nibble)
                # Reconstruct (matches decoder exactly)
                reconstructed = float(nibble) * scale + pred
                total_error  += (s - reconstructed) ** 2
                h2, h1 = h1, reconstructed

            if total_error < best_error:
                best_error   = total_error
                best_predict = predict
                best_shift   = shift
                best_nibbles = nibbles
                best_h1      = h1
                best_h2      = h2

    # Build 16-byte block
    block    = bytearray(16)
    block[0] = (best_predict << 4) | best_shift
    block[1] = flags
    for i in range(14):   # bytes [2..15]
        lo = best_nibbles[2 * i]     & 0xF   # two's complement 4-bit
        hi = best_nibbles[2 * i + 1] & 0xF
        block[2 + i] = (hi << 4) | lo

    return bytes(block), best_h1, best_h2


def pcm_to_vag_blocks(samples):
    """
    Encode a list of int16 PCM samples to a flat list of 16-byte VAG blocks.

    Pads the last block with silence if needed and appends an end-of-stream
    block (flags=0x07) at the end.
    """
    # Pad to multiple of 28
    remainder = len(samples) % SAMPLES_PER_BLOCK
    if remainder:
        samples = samples + [0] * (SAMPLES_PER_BLOCK - remainder)

    blocks = []
    hist1, hist2 = 0.0, 0.0
    n_blocks = len(samples) // SAMPLES_PER_BLOCK

    for i in range(n_blocks):
        chunk   = samples[i * SAMPLES_PER_BLOCK : (i + 1) * SAMPLES_PER_BLOCK]
        is_last = (i == n_blocks - 1)
        flags   = FLAG_END if is_last else FLAG_NORMAL
        block, hist1, hist2 = encode_vag_block(chunk, hist1, hist2, flags)
        blocks.append(block)

    return blocks


def blocks_to_vgp(blocks):
    """
    Pack VAG ADPCM blocks into VGP sector format.

    Layout per 2336-byte sector:
        bytes [0    .. 2303] = 144 VAG blocks (16 bytes each)
        bytes [2304 .. 2335] = 32 zero bytes (EDC area, not checked by game)
    """
    BLOCKS_PER_SECTOR = AUDIO_PER_SECTOR // BLOCK_SIZE  # 144

    out = bytearray()
    idx = 0
    while idx < len(blocks):
        sector_blocks = blocks[idx : idx + BLOCKS_PER_SECTOR]
        audio_data    = b''.join(sector_blocks)
        # Pad audio area to 2304 bytes if last sector is short
        if len(audio_data) < AUDIO_PER_SECTOR:
            audio_data += b'\x00' * (AUDIO_PER_SECTOR - len(audio_data))
        out += audio_data
        out += b'\x00' * 32   # EDC area
        idx += BLOCKS_PER_SECTOR

    return bytes(out)


# ── Audio extraction ──────────────────────────────────────────────────────────

def extract_pcm(audio_path, duration=None):
    """
    Extract 22050 Hz mono PCM (int16 LE) from any audio/video file using ffmpeg.

    Returns list of int16 samples.
    """
    cmd = [
        'ffmpeg', '-y',
        '-i', str(audio_path),
        '-ac', '1',              # mono
        '-ar', str(SAMPLE_RATE), # 22050 Hz
        '-f', 's16le',           # signed 16-bit little-endian PCM
    ]
    if duration:
        cmd += ['-t', str(duration)]

    with tempfile.NamedTemporaryFile(suffix='.pcm', delete=False) as tmp:
        pcm_path = tmp.name

    try:
        cmd.append(pcm_path)
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0 or not os.path.exists(pcm_path):
            print(f"ffmpeg error: {result.stderr[-500:]}", file=sys.stderr)
            sys.exit(1)

        with open(pcm_path, 'rb') as f:
            raw = f.read()
    finally:
        if os.path.exists(pcm_path):
            os.unlink(pcm_path)

    # Unpack as signed 16-bit LE
    n = len(raw) // 2
    samples = list(struct.unpack(f'<{n}h', raw[:n * 2]))
    return samples


# ── PAK (ZIP) injection ───────────────────────────────────────────────────────

def add_to_pak(pak_path, vgp_data, pak_entry_name, output_pak=None):
    """
    Add or replace an entry in a ZIP-based PAK file.

    If output_pak is None, modifies pak_path in place (writes to a temp file
    then replaces the original).
    """
    if output_pak is None:
        output_pak = pak_path

    with tempfile.NamedTemporaryFile(suffix='.pak', delete=False) as tmp:
        tmp_path = tmp.name

    try:
        with zipfile.ZipFile(pak_path, 'r') as zin, \
             zipfile.ZipFile(tmp_path, 'w', compression=zipfile.ZIP_STORED) as zout:
            # Copy existing entries (skip the one we're replacing, if present)
            for item in zin.infolist():
                if item.filename == pak_entry_name:
                    continue
                zout.writestr(item, zin.read(item.filename))
            # Write new entry
            zout.writestr(pak_entry_name, vgp_data)

        # Replace destination
        import shutil
        shutil.move(tmp_path, output_pak)
    except Exception:
        if os.path.exists(tmp_path):
            os.unlink(tmp_path)
        raise


# ── Main ──────────────────────────────────────────────────────────────────────

def main():
    parser = argparse.ArgumentParser(
        description="Encode audio to Buzz! PS2 VGP (Sony VAG ADPCM) format"
    )
    parser.add_argument("input",        help="Input audio/video file (any ffmpeg-supported format)")
    parser.add_argument("output",       help="Output .vgp file")
    parser.add_argument("--duration",   type=float, default=None,
                        help="Clip duration in seconds (default: entire audio)")
    parser.add_argument("--add-to",     dest="pak", default=None,
                        help="PAK file to inject VGP into (e.g. SONGCLIP.PAK)")
    parser.add_argument("--pak-name",   default=None,
                        help="Entry name inside PAK (e.g. Sound/1000758.vgp)")
    parser.add_argument("--pak-output", default=None,
                        help="Output PAK path (default: overwrite --add-to in place)")
    args = parser.parse_args()

    print(f"Input:  {args.input}")
    print(f"Output: {args.output}")
    if args.duration:
        print(f"Duration: {args.duration}s")
    print()

    print("Extracting PCM audio (22050 Hz mono) via ffmpeg...")
    samples = extract_pcm(args.input, args.duration)
    duration = len(samples) / SAMPLE_RATE
    print(f"  {len(samples):,} samples  ({duration:.2f}s)")
    print()

    print("Encoding VAG ADPCM blocks (5-predictor, optimal shift selection)...")
    blocks = pcm_to_vag_blocks(samples)
    print(f"  {len(blocks)} blocks  ({len(blocks) * SAMPLES_PER_BLOCK} samples encoded)")

    sectors = (len(blocks) + 143) // 144   # 144 blocks per sector
    print(f"  {sectors} sectors  ({sectors * SECTOR_SIZE:,} bytes)")
    print()

    vgp_data = blocks_to_vgp(blocks)

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, 'wb') as f:
        f.write(vgp_data)
    print(f"Written: {args.output}  ({len(vgp_data):,} bytes)")

    if args.pak:
        if not args.pak_name:
            print("Error: --pak-name is required when using --add-to", file=sys.stderr)
            sys.exit(1)
        pak_out = args.pak_output or args.pak
        print(f"\nInjecting into PAK:  {args.pak_name} → {pak_out}")
        add_to_pak(args.pak, vgp_data, args.pak_name, pak_out)
        size_mb = os.path.getsize(pak_out) / 1024 / 1024
        print(f"  Done: {pak_out}  ({size_mb:.1f} MB)")


if __name__ == "__main__":
    main()
