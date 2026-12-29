#!/usr/bin/env python3
"""
video_to_rsv.py — Encode a video file into a Buzz! PS2 game-format video RSV.

Game format (reverse-engineered from SCES_553.86, see doc/RSV_VIDEO_CLIPS.md):

Each frame:
    u16 LE  sample_count          (sample_rate / fps, e.g. 24000/25 = 960)
    s16[4]  ADPCM history         h1_L, h2_L, h1_R, h2_R (state before this frame)
    N×32B   SPU ADPCM blocks      N = ceil(count/28), interleaved [L 16B][R 16B]
    pad     to 16-byte alignment
    u8      CTRL = 0x00           (same IPU mode as pics001)
    ...     IPU intra bitstream   (MBA codes, continuous DC pred, column-major MBs)
    pad     to 16-byte alignment

Header audio fields: 0x14 = sample rate (24000), 0x18 = 0x000B (stereo),
0x1A = 0x0010, 0x1C = 1.

Usage:
    python3 tools/video_to_rsv.py input.mp4 output.rsv \
        [--width 320] [--height 240] [--fps 25] [--qscale 2] [--duration 15]
"""

import argparse
import os
import struct
import subprocess
import sys
import tempfile

import numpy as np
from scipy.fft import dctn

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rsv_tool import (LUMA_DC_SIZE_TABLE, CHROMA_DC_SIZE_TABLE,
                      DEFAULT_INTRA_MATRIX, ZIGZAG_ORDER)


# ============================================================================
#  Fast bit writer
# ============================================================================

class FastBitWriter:
    def __init__(self):
        self.buf = bytearray()
        self.acc = 0
        self.nbits = 0

    def write(self, value, num_bits):
        self.acc = (self.acc << num_bits) | (value & ((1 << num_bits) - 1))
        self.nbits += num_bits
        while self.nbits >= 8:
            self.nbits -= 8
            self.buf.append((self.acc >> self.nbits) & 0xFF)
        self.acc &= (1 << self.nbits) - 1

    def get_bytes(self):
        if self.nbits > 0:
            return bytes(self.buf) + bytes([(self.acc << (8 - self.nbits)) & 0xFF])
        return bytes(self.buf)


# ============================================================================
#  Video: IPU intra bitstream (CTRL=0x00, identical to pics001)
# ============================================================================

# MPEG-2 Table B-14 (run, level) -> (code, length); sign bit appended after
TABLE_B14_NEXT = {
    (0, 1): (0b11, 2), (1, 1): (0b011, 3),
    (0, 2): (0b0100, 4), (2, 1): (0b0101, 4),
    (0, 3): (0b00101, 5), (4, 1): (0b00110, 5), (3, 1): (0b00111, 5),
    (7, 1): (0b000100, 6), (6, 1): (0b000101, 6), (1, 2): (0b000110, 6),
    (5, 1): (0b000111, 6),
    (2, 2): (0b0000100, 7), (9, 1): (0b0000101, 7), (0, 4): (0b0000110, 7),
    (8, 1): (0b0000111, 7),
    (13, 1): (0b00100000, 8), (0, 6): (0b00100001, 8), (12, 1): (0b00100010, 8),
    (11, 1): (0b00100011, 8), (3, 2): (0b00100100, 8), (1, 3): (0b00100101, 8),
    (0, 5): (0b00100110, 8), (10, 1): (0b00100111, 8),
    (16, 1): (0b0000001000, 10), (5, 2): (0b0000001001, 10), (0, 7): (0b0000001010, 10),
    (2, 3): (0b0000001011, 10), (1, 4): (0b0000001100, 10), (15, 1): (0b0000001101, 10),
    (14, 1): (0b0000001110, 10), (4, 2): (0b0000001111, 10),
    (0, 11): (0b000000010000, 12), (8, 2): (0b000000010001, 12), (4, 3): (0b000000010010, 12),
    (0, 10): (0b000000010011, 12), (2, 4): (0b000000010100, 12), (7, 2): (0b000000010101, 12),
    (21, 1): (0b000000010110, 12), (20, 1): (0b000000010111, 12), (0, 9): (0b000000011000, 12),
    (19, 1): (0b000000011001, 12), (18, 1): (0b000000011010, 12), (1, 5): (0b000000011011, 12),
    (3, 3): (0b000000011100, 12), (0, 8): (0b000000011101, 12), (6, 2): (0b000000011110, 12),
    (17, 1): (0b000000011111, 12),
    (10, 2): (0b0000000010000, 13), (9, 2): (0b0000000010001, 13), (5, 3): (0b0000000010010, 13),
    (3, 4): (0b0000000010011, 13), (2, 5): (0b0000000010100, 13), (1, 7): (0b0000000010101, 13),
    (1, 6): (0b0000000010110, 13), (0, 15): (0b0000000010111, 13), (0, 14): (0b0000000011000, 13),
    (0, 13): (0b0000000011001, 13), (0, 12): (0b0000000011010, 13), (26, 1): (0b0000000011011, 13),
    (25, 1): (0b0000000011100, 13), (24, 1): (0b0000000011101, 13), (23, 1): (0b0000000011110, 13),
    (22, 1): (0b0000000011111, 13),
}

ZIGZAG = np.array(ZIGZAG_ORDER, dtype=np.int64)

# DCT normalization matrix: F[u,v] = C(u)*C(v) * dctn(block) / 16
_Cu = np.ones(8)
_Cu[0] = 1.0 / np.sqrt(2.0)
C_MATRIX = np.outer(_Cu, _Cu)


def quantize_blocks(blocks, qscale):
    """DCT + quantize a stack of 8x8 blocks → (dc_values, zigzag-ordered coeffs)."""
    F = C_MATRIX * dctn(blocks.astype(np.float64), type=2, axes=(-2, -1)) / 16.0
    dc = np.round(F[:, 0, 0] / 8.0).astype(np.int64)
    W = DEFAULT_INTRA_MATRIX.astype(np.float64)
    raw = F * 16.0 / (qscale * W)
    q = np.sign(raw) * np.floor(np.abs(raw) + 0.5)
    q = np.clip(q, -2047, 2047).astype(np.int64)
    zz = q.reshape(len(blocks), 64)[:, ZIGZAG]  # zz[:,0] unused (DC handled apart)
    return dc, zz


def write_dc_diff(bw, diff, is_luma):
    if diff == 0:
        size = 0
    else:
        size = int(diff).bit_length() if diff > 0 else int(-diff).bit_length()
    table = LUMA_DC_SIZE_TABLE if is_luma else CHROMA_DC_SIZE_TABLE
    code, length = table[size]
    bw.write(code, length)
    if size > 0:
        if diff > 0:
            bw.write(int(diff), size)
        else:
            bw.write(int(diff) + (1 << size) - 1, size)


def write_ac(bw, zz_row):
    nz = np.nonzero(zz_row[1:])[0]
    prev = 0
    for idx in nz:
        i = int(idx) + 1
        run = i - prev - 1
        level = int(zz_row[i])
        key = (run, abs(level))
        if key in TABLE_B14_NEXT:
            code, length = TABLE_B14_NEXT[key]
            bw.write(code, length)
            bw.write(1 if level < 0 else 0, 1)
        else:
            bw.write(0b000001, 6)   # escape
            bw.write(run, 6)
            bw.write(level & 0xFFF, 12)
        prev = i
    bw.write(0b10, 2)  # EOB


def encode_frame_video(Y, Cb, Cr, width, height, qscale_code):
    """Encode one YUV420 frame → CTRL=0x00 IPU bitstream bytes (16-byte padded)."""
    mb_w, mb_h = width // 16, height // 16
    qscale = qscale_code * 2

    def plane_blocks(P):
        h, w = P.shape
        return P.reshape(h // 8, 8, w // 8, 8).transpose(0, 2, 1, 3).reshape(-1, 8, 8)

    dcY, zzY = quantize_blocks(plane_blocks(Y), qscale)
    dcCb, zzCb = quantize_blocks(plane_blocks(Cb), qscale)
    dcCr, zzCr = quantize_blocks(plane_blocks(Cr), qscale)
    ybw = width // 8   # luma blocks per row
    cbw = width // 16  # chroma blocks per row

    bw = FastBitWriter()
    dc_pred = [128, 128, 128]

    for mb_idx in range(mb_w * mb_h):
        mb_col = mb_idx // mb_h  # column-major MB order
        mb_row = mb_idx % mb_h

        if mb_idx == 0:
            bw.write(0b01, 2)            # macroblock type: Intra + Quant
            bw.write(qscale_code, 5)
        else:
            bw.write(1, 1)               # MBA increment = 1
            bw.write(1, 1)               # macroblock type: Intra

        by, bx = mb_row * 2, mb_col * 2  # luma block coords
        block_ids = [
            (0, by * ybw + bx), (0, by * ybw + bx + 1),
            (0, (by + 1) * ybw + bx), (0, (by + 1) * ybw + bx + 1),
            (1, mb_row * cbw + mb_col), (2, mb_row * cbw + mb_col),
        ]
        for cc, bid in block_ids:
            dc, zz = ((dcY, zzY), (dcCb, zzCb), (dcCr, zzCr))[cc]
            write_dc_diff(bw, int(dc[bid]) - dc_pred[cc], cc == 0)
            dc_pred[cc] = int(dc[bid])
            write_ac(bw, zz[bid])

    frame = bytearray([0x00])  # CTRL byte
    frame.extend(bw.get_bytes())
    # end-of-bitstream start code: every original frame (videos and pics
    # atlases) ends with byte-aligned 00 00 01 B0 — the IPU player stalls
    # without it (frame-by-frame video, audio starvation, restart)
    frame.extend(b'\x00\x00\x01\xb0')
    while len(frame) % 16 != 0:
        frame.append(0x00)
    return bytes(frame)


# ============================================================================
#  Audio: SPU ADPCM (VAG) encoder
# ============================================================================

ADPCM_FILTERS = [(0, 0), (60, 0), (115, -52), (98, -55), (122, -60)]


def encode_adpcm_block(samples28, h1, h2):
    """Closed-loop encode 28 samples → (16-byte block, h1, h2)."""
    best = None
    for filt, (f0, f1) in enumerate(ADPCM_FILTERS):
        # open-loop residual estimate (source history) to pick the shift
        max_r = 1
        ph1, ph2 = h1, h2
        for s in samples28:
            r = int(s) - ((ph1 * f0 + ph2 * f1) >> 6)
            if abs(r) > max_r:
                max_r = abs(r)
            ph2, ph1 = ph1, int(s)
        shift = 12
        while shift > 0 and ((7 << 12) >> shift) < max_r:
            shift -= 1
        # closed-loop encode
        nibbles = []
        ch1, ch2 = h1, h2
        err = 0
        for s in samples28:
            pred = (ch1 * f0 + ch2 * f1) >> 6
            r = int(s) - pred
            nib = (r * (1 << shift) + (1 << 11)) >> 12  # rounded
            nib = max(-8, min(7, nib))
            rec = ((nib << 12) >> shift) + pred
            rec = max(-32768, min(32767, rec))
            err += (int(s) - rec) ** 2
            nibbles.append(nib & 0xF)
            ch2, ch1 = ch1, rec
        if best is None or err < best[0]:
            best = (err, filt, shift, nibbles, ch1, ch2)
    _, filt, shift, nibbles, ch1, ch2 = best
    block = bytearray(16)
    block[0] = (filt << 4) | shift
    for i in range(14):
        block[2 + i] = nibbles[2 * i] | (nibbles[2 * i + 1] << 4)
    return bytes(block), ch1, ch2


def adpcm_decode_state(block, h1, h2, nsamples):
    """Decode the first nsamples of a block, returning (h1, h2) after them."""
    shift = block[0] & 0x0F
    filt = (block[0] >> 4) & 0x0F
    f0, f1 = ADPCM_FILTERS[filt]
    n = 0
    for byte in block[2:16]:
        for nib in (byte & 0x0F, byte >> 4):
            if n >= nsamples:
                return h1, h2
            s = nib << 12
            if s & 0x8000:
                s -= 0x10000
            s >>= shift
            s += (h1 * f0 + h2 * f1) >> 6
            s = max(-32768, min(32767, s))
            h2, h1 = h1, s
            n += 1
    return h1, h2


def encode_channel_frame(samples, start, count, nblk, h1, h2):
    """Encode one frame of one audio channel.

    Encodes nblk blocks (nblk*28 >= count samples from `start`), and captures
    the decoder state right after `count` samples (the frame boundary) so the
    next frame resumes seamlessly even though the last block overlaps it.

    Returns (list of 16-byte blocks, state_after_count, header_state)
    """
    header_state = (h1, h2)
    blocks = []
    boundary_state = None
    pos = 0
    for b in range(nblk):
        seg = samples[start + pos:start + pos + 28]
        if len(seg) < 28:
            seg = np.concatenate([seg, np.zeros(28 - len(seg), dtype=np.int64)])
        prev_state = (h1, h2)
        block, h1, h2 = encode_adpcm_block(seg, h1, h2)
        blocks.append(block)
        if pos + 28 == count:
            boundary_state = (h1, h2)
        elif pos < count < pos + 28:
            boundary_state = adpcm_decode_state(block, *prev_state, count - pos)
        pos += 28
    if boundary_state is None:
        boundary_state = (h1, h2)
    return blocks, boundary_state, header_state


# ============================================================================
#  Extraction (ffmpeg)
# ============================================================================

def extract_video_yuv(path, width, height, fps, duration):
    with tempfile.NamedTemporaryFile(suffix='.yuv', delete=False) as tmp:
        yuv_path = tmp.name
    cmd = ['ffmpeg', '-y', '-i', str(path)]
    if duration:
        cmd += ['-t', str(duration)]
    cmd += ['-vf', f'scale={width}:{height},fps={fps}',
            '-pix_fmt', 'yuv420p', '-f', 'rawvideo', yuv_path]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if not os.path.exists(yuv_path) or os.path.getsize(yuv_path) == 0:
        raise RuntimeError(f"ffmpeg video extraction failed: {result.stderr[-300:]}")
    data = open(yuv_path, 'rb').read()
    os.unlink(yuv_path)
    fsize = width * height * 3 // 2
    frames = []
    for off in range(0, len(data) - fsize + 1, fsize):
        Y = np.frombuffer(data, np.uint8, width * height, off).reshape(height, width)
        Cb = np.frombuffer(data, np.uint8, width * height // 4,
                           off + width * height).reshape(height // 2, width // 2)
        Cr = np.frombuffer(data, np.uint8, width * height // 4,
                           off + width * height * 5 // 4).reshape(height // 2, width // 2)
        frames.append((Y, Cb, Cr))
    return frames


def extract_audio_pcm(path, sample_rate, duration):
    """Extract stereo s16 PCM. Returns (L, R) int64 arrays, or (None, None)."""
    with tempfile.NamedTemporaryFile(suffix='.pcm', delete=False) as tmp:
        pcm_path = tmp.name
    cmd = ['ffmpeg', '-y', '-i', str(path)]
    if duration:
        cmd += ['-t', str(duration)]
    cmd += ['-vn', '-ac', '2', '-ar', str(sample_rate), '-f', 's16le', pcm_path]
    subprocess.run(cmd, capture_output=True, text=True)
    if not os.path.exists(pcm_path) or os.path.getsize(pcm_path) == 0:
        if os.path.exists(pcm_path):
            os.unlink(pcm_path)
        return None, None
    raw = np.frombuffer(open(pcm_path, 'rb').read(), dtype='<i2')
    os.unlink(pcm_path)
    return raw[0::2].astype(np.int64), raw[1::2].astype(np.int64)


# ============================================================================
#  Container
# ============================================================================

def build_rsv(frames_data, width, height, fps, sample_rate):
    n = len(frames_data)
    first_off = (0x20 + n * 4 + 15) & ~15
    offsets = []
    cur = first_off
    for fd in frames_data:
        offsets.append(cur)
        cur += len(fd)
    out = bytearray()
    out += b'rsv1'
    out += struct.pack('<I', cur - 0x20)                      # data_size
    out += struct.pack('<H', width)
    out += struct.pack('<H', height)
    out += struct.pack('<I', n)
    out += struct.pack('<I', fps)
    out += struct.pack('<I', sample_rate)                     # 0x14: sample rate
    out += struct.pack('<H', 0x000B if sample_rate else 0)    # 0x18: flags (bit3=stereo)
    out += struct.pack('<H', 0x0010 if sample_rate else 0)    # 0x1A
    out += struct.pack('<I', 1 if sample_rate else 0)         # 0x1C
    for off in offsets:
        out += struct.pack('<I', off)
    out += b'\x00' * (first_off - len(out))
    for fd in frames_data:
        out += fd
    return bytes(out)


def main():
    ap = argparse.ArgumentParser(description="Encode video to Buzz! PS2 game-format RSV")
    ap.add_argument("input")
    ap.add_argument("output")
    ap.add_argument("--width", type=int, default=320)
    ap.add_argument("--height", type=int, default=240)
    ap.add_argument("--fps", type=int, default=25)
    ap.add_argument("--qscale", type=int, default=2, help="qscale code 1-31 (lower=better)")
    ap.add_argument("--duration", type=float, default=None)
    ap.add_argument("--sample-rate", type=int, default=24000)
    args = ap.parse_args()

    if args.width % 16 or args.height % 16:
        sys.exit("width/height must be multiples of 16")
    if args.sample_rate % args.fps:
        sys.exit("sample rate must be a multiple of fps")
    count = args.sample_rate // args.fps
    nblk = (count + 27) // 28

    print(f"Extracting video ({args.width}x{args.height} @ {args.fps}fps)...")
    frames = extract_video_yuv(args.input, args.width, args.height, args.fps, args.duration)
    print(f"  {len(frames)} frames")

    print(f"Extracting audio ({args.sample_rate} Hz stereo)...")
    L, R = extract_audio_pcm(args.input, args.sample_rate, args.duration)
    if L is None:
        print("  no audio track — encoding silence")
        L = np.zeros(len(frames) * count, np.int64)
        R = L
    need = len(frames) * count + nblk * 28
    if len(L) < need:
        L = np.concatenate([L, np.zeros(need - len(L), np.int64)])
        R = np.concatenate([R, np.zeros(need - len(R), np.int64)])

    print("Encoding frames (audio ADPCM + video IPU)...")
    frames_data = []
    stateL = (0, 0)
    stateR = (0, 0)
    for i, (Y, Cb, Cr) in enumerate(frames):
        blocksL, stateL, hdrL = encode_channel_frame(L, i * count, count, nblk, *stateL)
        blocksR, stateR, hdrR = encode_channel_frame(R, i * count, count, nblk, *stateR)

        sec = bytearray()
        sec += struct.pack('<H', count)
        sec += struct.pack('<4h', hdrL[0], hdrL[1], hdrR[0], hdrR[1])
        for bL, bR in zip(blocksL, blocksR):
            sec += bL
            sec += bR
        while len(sec) % 16 != 0:
            sec.append(0x00)

        sec += encode_frame_video(Y, Cb, Cr, args.width, args.height, args.qscale)
        frames_data.append(bytes(sec))
        if (i + 1) % 50 == 0 or i + 1 == len(frames):
            print(f"  {i + 1}/{len(frames)}")

    rsv = build_rsv(frames_data, args.width, args.height, args.fps, args.sample_rate)
    with open(args.output, 'wb') as f:
        f.write(rsv)
    print(f"Wrote {args.output}: {len(rsv):,} bytes, {len(frames)} frames, "
          f"{len(frames) / args.fps:.1f}s, audio {args.sample_rate} Hz stereo")


if __name__ == "__main__":
    main()
