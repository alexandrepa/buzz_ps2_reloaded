#!/usr/bin/env python3
"""
RSV Tool - Extract, replace, and rebuild Buzz! Quiz TV PS2 RSV video files.

RSV files contain PS2 IPU-compressed frames (MPEG-2 I-frame macroblock data).
This tool can:
  - Extract all frames as PNG images
  - Replace specific frames with new images
  - Rebuild RSV files from modified frames

Usage:
  python3 rsv_tool.py extract <input.rsv> <output_dir>
  python3 rsv_tool.py replace <input.rsv> <output.rsv> --frame 100 image.png [--frame 200 image2.png ...]
  python3 rsv_tool.py info <input.rsv>

Format details:
  - RSV header: "rsv1"(4B) + data_size(4B) + width(u16) + height(u16) + num_frames(u32) + fps(u32) + reserved(8B)
  - Frame offset table: num_frames × u32 at offset 0x20
  - Frame data: byte0=CTRL(0x00) + MPEG-2 macroblock bitstream
  - Decoded via PS2 IPU IDEC command (MPEG-2 I-frame decode)
"""

import struct
import sys
import os
import subprocess
import tempfile
import argparse
from pathlib import Path
from PIL import Image

# ============================================================================
#  BitWriter - writes individual bits to a byte stream
# ============================================================================

class BitWriter:
    def __init__(self):
        self.data = bytearray()
        self.byte = 0
        self.bit_pos = 0

    def write_bits(self, value, num_bits):
        for i in range(num_bits - 1, -1, -1):
            bit = (value >> i) & 1
            self.byte = (self.byte << 1) | bit
            self.bit_pos += 1
            if self.bit_pos == 8:
                self.data.append(self.byte)
                self.byte = 0
                self.bit_pos = 0

    def align_byte(self):
        if self.bit_pos > 0:
            self.write_bits(0, 8 - self.bit_pos)

    def get_bytes(self):
        if self.bit_pos > 0:
            b = self.byte << (8 - self.bit_pos)
            return bytes(self.data) + bytes([b])
        return bytes(self.data)

    def write_raw_bytes(self, raw_bytes):
        for b in raw_bytes:
            self.write_bits(b, 8)


# ============================================================================
#  RSV File I/O
# ============================================================================

class RSVFile:
    """Parse and manipulate RSV video container files."""

    def __init__(self, path=None):
        self.magic = b'rsv1'
        self.data_size = 0
        self.width = 0
        self.height = 0
        self.num_frames = 0
        self.fps = 0
        # Header 0x14..0x1F: 0x14 = audio rate (video clips), 0x1C = flags (bit 0 read by the
        # game, set to 1 in every original file). Kept verbatim on save.
        self.reserved = b'\x00' * 8 + b'\x01\x00\x00\x00'
        self.frame_offsets = []
        self.frame_data = []  # list of bytes for each frame

        if path:
            self.load(path)

    def load(self, path):
        with open(path, 'rb') as f:
            self.magic = f.read(4)
            assert self.magic == b'rsv1', f"Not an RSV file: magic={self.magic}"
            self.data_size = struct.unpack('<I', f.read(4))[0]
            self.width = struct.unpack('<H', f.read(2))[0]
            self.height = struct.unpack('<H', f.read(2))[0]
            self.num_frames = struct.unpack('<I', f.read(4))[0]
            self.fps = struct.unpack('<I', f.read(4))[0]
            self.reserved = f.read(12)

            # Read frame offset table
            f.seek(0x20)
            self.frame_offsets = []
            for _ in range(self.num_frames):
                self.frame_offsets.append(struct.unpack('<I', f.read(4))[0])

            # Read frame data
            f.seek(0, 2)
            file_size = f.tell()
            self.frame_data = []
            for i in range(self.num_frames):
                start = self.frame_offsets[i]
                # Like the game (RSV_FrameSize 0x2A6178): the last frame ends at data_size,
                # trailing zero padding is not part of it.
                end = self.frame_offsets[i + 1] if i + 1 < self.num_frames \
                    else min(file_size, self.data_size + 0x20)
                f.seek(start)
                self.frame_data.append(f.read(end - start))

    def save(self, path):
        # The game expects the first frame at (nframes*4 + 0x2F) & ~0xF, i.e. the offset
        # table padded to 16 bytes (RSV_OnHeaderLoaded 0x2A63A0); frames must stay 16-byte
        # aligned for the IPU DMA. An unaligned table freezes every picture question.
        header_size = (0x20 + self.num_frames * 4 + 0xF) & ~0xF
        # Calculate frame offsets
        offset = header_size
        new_offsets = []
        for fd in self.frame_data:
            new_offsets.append(offset)
            offset += len(fd)

        total_data_size = offset - 0x20  # data after the first 0x20 bytes

        with open(path, 'wb') as f:
            f.write(self.magic)
            f.write(struct.pack('<I', total_data_size))
            f.write(struct.pack('<H', self.width))
            f.write(struct.pack('<H', self.height))
            f.write(struct.pack('<I', self.num_frames))
            f.write(struct.pack('<I', self.fps))
            f.write(self.reserved[:12].ljust(12, b'\x00'))

            # Write frame offset table, zero-padded to the 16-byte aligned first frame
            for off in new_offsets:
                f.write(struct.pack('<I', off))
            f.write(b'\x00' * (header_size - f.tell()))

            # Write frame data
            for fd in self.frame_data:
                f.write(fd)

    def info(self):
        sizes = [len(fd) for fd in self.frame_data]
        print(f"RSV File Info:")
        print(f"  Resolution: {self.width}x{self.height}")
        print(f"  Frames: {self.num_frames}")
        print(f"  FPS: {self.fps}")
        print(f"  Frame sizes: min={min(sizes)}, max={max(sizes)}, avg={sum(sizes)//len(sizes)}")
        total = sum(sizes)
        print(f"  Total data: {total} bytes ({total/1024/1024:.1f} MB)")


# ============================================================================
#  Frame Decoding: IPU frame data -> MPEG-2 ES -> PNG
# ============================================================================

def build_mpeg2_wrapper(width, height, macroblock_data):
    """
    Wrap IPU macroblock data into a valid MPEG-2 Elementary Stream.

    The PS2 IPU IDEC expects macroblock data starting with macroblock_type
    (no MBA for the first macroblock). Standard MPEG-2 slices expect MBA
    before the first macroblock type. So we prepend MBA=1 (1 bit).

    IPU parameters (from game ELF analysis):
      - intra_dc_precision = 0 (8-bit)
      - frame_pred_frame_dct = 1
      - q_scale_type = 0 (linear)
      - intra_vlc_format = 0 (Table B-14)
      - alternate_scan = 0 (zigzag)
      - No custom quantization matrix (use MPEG-2 default)
      - IDEC QSC = 1
    """
    bw = BitWriter()

    # Sequence Header
    bw.write_bits(0x000001B3, 32)
    bw.write_bits(width, 12)
    bw.write_bits(height, 12)
    bw.write_bits(1, 4)            # aspect_ratio (square pixels)
    bw.write_bits(3, 4)            # frame_rate (25fps)
    bw.write_bits(400000 >> 2, 18) # bit_rate
    bw.write_bits(1, 1)            # marker
    bw.write_bits(112, 10)         # vbv_buffer_size
    bw.write_bits(0, 1)            # constrained
    bw.write_bits(0, 1)            # load_intra_matrix = 0 (use default)
    bw.write_bits(0, 1)            # load_non_intra_matrix = 0

    # Sequence Extension
    bw.write_bits(0x000001B5, 32)
    bw.write_bits(0x1, 4)          # seq ext ID
    bw.write_bits(0x48, 8)         # profile/level
    bw.write_bits(1, 1)            # progressive
    bw.write_bits(1, 2)            # chroma 4:2:0
    bw.write_bits(0, 2 + 2)       # size extensions
    bw.write_bits(0, 12)           # bitrate ext
    bw.write_bits(1, 1)            # marker
    bw.write_bits(0, 8)            # vbv ext
    bw.write_bits(0, 1)            # low_delay
    bw.write_bits(0, 2 + 5)       # frame_rate ext

    # GOP
    bw.write_bits(0x000001B8, 32)
    bw.write_bits(0, 1 + 5 + 6)   # drop + hours + minutes
    bw.write_bits(1, 1)            # marker
    bw.write_bits(0, 6 + 6)       # seconds + pictures
    bw.write_bits(1, 1)            # closed_gop
    bw.write_bits(0, 1)            # broken_link
    bw.align_byte()

    # Picture Header
    bw.write_bits(0x00000100, 32)
    bw.write_bits(0, 10)           # temporal_ref
    bw.write_bits(1, 3)            # I-type
    bw.write_bits(0xFFFF, 16)      # vbv_delay
    bw.align_byte()

    # Picture Coding Extension
    bw.write_bits(0x000001B5, 32)
    bw.write_bits(0x8, 4)          # pic coding ext ID
    bw.write_bits(0xFFFF, 16)      # f_codes (all 1111)
    bw.write_bits(0, 2)            # intra_dc_precision = 0 (8-bit)
    bw.write_bits(3, 2)            # picture_structure = frame
    bw.write_bits(0, 1)            # top_field_first
    bw.write_bits(1, 1)            # frame_pred_frame_dct = 1
    bw.write_bits(0, 1)            # concealment_mv
    bw.write_bits(0, 1)            # q_scale_type = 0 (linear)
    bw.write_bits(0, 1)            # intra_vlc_format = 0
    bw.write_bits(0, 1)            # alternate_scan = 0
    bw.write_bits(0, 1)            # repeat_first_field
    bw.write_bits(1, 1)            # chroma_420_type
    bw.write_bits(1, 1)            # progressive_frame
    bw.write_bits(0, 1)            # composite_display
    bw.align_byte()

    # Slice Header (slice 1)
    bw.write_bits(0x00000101, 32)
    bw.write_bits(1, 5)            # quantiser_scale_code = 1
    bw.write_bits(0, 1)            # extra_bit = 0

    # MBA = 1 for first macroblock
    bw.write_bits(1, 1)

    # Raw macroblock data
    bw.write_raw_bytes(macroblock_data)

    result = bytearray(bw.get_bytes())
    result.extend(bytes([0x00, 0x00, 0x01, 0xB7]))  # sequence_end
    return bytes(result)


def decode_frame_to_png(frame_data, width, height, output_path):
    """Decode an RSV frame to a PNG file using pure Python IPU decoder."""
    from rsv_extract import decode_ipu_frame, yuv420_to_rgb
    Y, Cb, Cr = decode_ipu_frame(frame_data, width, height)
    rgb = yuv420_to_rgb(Y, Cb, Cr)
    Image.fromarray(rgb, 'RGB').save(output_path)


# ============================================================================
#  Frame Encoding: PNG -> YUV420P -> IPU macroblock data
# ============================================================================

import numpy as np
from scipy.fftpack import dctn

# Default MPEG-2 intra quantization matrix (raster/row order)
DEFAULT_INTRA_MATRIX = np.array([
     8, 16, 19, 22, 26, 27, 29, 34,
    16, 16, 22, 24, 27, 29, 34, 37,
    19, 22, 26, 27, 29, 34, 34, 38,
    22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48,
    26, 27, 29, 32, 35, 40, 48, 58,
    26, 27, 29, 34, 38, 46, 56, 69,
    27, 29, 35, 38, 46, 56, 69, 83
], dtype=np.float64).reshape(8, 8)

# Zigzag scan order (index into 8x8 block stored row-major)
ZIGZAG_ORDER = [
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
]

# MPEG-2 scan reorder for IPU: maps raster position to scan position
# Used in PCSX2: scan[i] = ((j & 0x36) >> 1) | ((j & 0x09) << 2)
# where j = mpeg2_scan_norm[i]
SCAN_NORM = ZIGZAG_ORDER  # Standard zigzag for AS=0


# === DC coefficient VLC tables (MPEG-2 Table B-12 for luma, B-13 for chroma) ===

# Luma DC size codes (size -> (code, length))
LUMA_DC_SIZE_TABLE = {
    0:  (0b100, 3),
    1:  (0b00, 2),
    2:  (0b01, 2),
    3:  (0b101, 3),
    4:  (0b110, 3),
    5:  (0b1110, 4),
    6:  (0b11110, 5),
    7:  (0b111110, 6),
    8:  (0b1111110, 7),
    9:  (0b11111110, 8),
    10: (0b111111110, 9),
    11: (0b1111111110, 10),
}

# Chroma DC size codes
CHROMA_DC_SIZE_TABLE = {
    0:  (0b00, 2),
    1:  (0b01, 2),
    2:  (0b10, 2),
    3:  (0b110, 3),
    4:  (0b1110, 4),
    5:  (0b11110, 5),
    6:  (0b111110, 6),
    7:  (0b1111110, 7),
    8:  (0b11111110, 8),
    9:  (0b111111110, 9),
    10: (0b1111111110, 10),
    11: (0b11111111110, 11),
}

# === AC coefficient VLC table (MPEG-2 Table B-14) ===
# (run, level) -> (code, length)
# Only common codes; escape code used for others.

AC_VLC_TABLE_B14 = {
    # EOB
    'EOB': (0b10, 2),
    # run=0
    (0, 1): (0b11, 2),
    (0, 2): (0b0100, 4),
    (0, 3): (0b00101, 5),
    (0, 4): (0b0000110, 7),
    (0, 5): (0b00100110, 8),
    (0, 6): (0b00100001, 8),
    (0, 7): (0b000000100, 9),   # unofficial, use escape
    (0, 8): (0b000000101, 9),   # unofficial
    (0, 9): (0b000000110, 9),
    (0,10): (0b0000000110, 10),
    (0,11): (0b0000000111, 10),
    (0,12): (0b00000000100, 11),
    (0,13): (0b00000000101, 11),
    (0,14): (0b00000000110, 11),
    (0,15): (0b00000000111, 11),
    # run=1
    (1, 1): (0b011, 3),
    (1, 2): (0b0000110, 7),  # ambiguous with run=0,level=4
    (1, 3): (0b00100101, 8),
    (1, 4): (0b000000111, 9),
    # run=2
    (2, 1): (0b00110, 5),
    (2, 2): (0b00100100, 8),
    # run=3
    (3, 1): (0b00111, 5),
    (3, 2): (0b000000100, 9),  # ambiguous
    # run=4
    (4, 1): (0b000110, 6),
    (4, 2): (0b000000101, 9),  # ambiguous
    # run=5
    (5, 1): (0b000111, 6),
    # run=6
    (6, 1): (0b0000100, 7),
    # run=7
    (7, 1): (0b0000101, 7),
    # run=8-16
    (8, 1): (0b00100111, 8),
    (9, 1): (0b00100011, 8),
    (10, 1): (0b00100010, 8),
    (11, 1): (0b00100000, 8),
    (12, 1): (0b0000000100, 10),
    (13, 1): (0b0000000101, 10),
    (14, 1): (0b0000000110, 10),
    (15, 1): (0b0000000111, 10),
    (16, 1): (0b00000000100, 11),
    (17, 1): (0b00000000101, 11),
    (18, 1): (0b00000000110, 11),
    # run=26-31 (higher runs)
    (26, 1): (0b00000000111, 11),
}

# Build a proper Table B-14 with correct VLC codes
# Actually, let me use escape codes for everything to keep it simple and correct.
# Escape code: 000001 (6 bits), then run(6 bits), then signed level(12 bits)
ESCAPE_CODE = (0b000001, 6)


def encode_dc_diff(diff, is_luma):
    """Encode DC coefficient difference using VLC."""
    bw = BitWriter()
    diff = int(diff)  # Ensure native Python int

    if diff == 0:
        size = 0
    else:
        size = diff.bit_length() if diff > 0 else (-diff).bit_length()
        if size > 11:
            size = 11  # Clamp

    table = LUMA_DC_SIZE_TABLE if is_luma else CHROMA_DC_SIZE_TABLE
    code, length = table[size]
    bw.write_bits(code, length)

    if size > 0:
        if diff > 0:
            bw.write_bits(diff, size)
        else:
            bw.write_bits(diff + (1 << size) - 1, size)

    return bw


def encode_ac_coefficients(coeffs):
    """
    Encode AC coefficients (zigzag-ordered, index 1..63) using MPEG-2 Table B-14.
    Uses proper VLC codes for common run/level pairs, escape for the rest.
    """
    bw = BitWriter()

    # Table B-14 "next" VLC codes: (run, level) -> (code_bits, code_length)
    # Sign bit (0=positive, 1=negative) is appended separately after the code
    # Derived from PCSX2's mpeg2_vlc.h DCTtabSet (authoritative for PS2 IPU)
    TABLE_B14_NEXT = {
        # 2-bit codes (from next[12])
        (0, 1):  (0b11, 2),
        # 3-bit codes
        (1, 1):  (0b011, 3),
        # 4-bit codes
        (0, 2):  (0b0100, 4),
        (2, 1):  (0b0101, 4),
        # 5-bit codes (from tab0 indices 36-59)
        (0, 3):  (0b00101, 5),
        (4, 1):  (0b00110, 5),
        (3, 1):  (0b00111, 5),
        # 6-bit codes (from tab0 indices 12-27)
        (7, 1):  (0b000100, 6),
        (6, 1):  (0b000101, 6),
        (1, 2):  (0b000110, 6),
        (5, 1):  (0b000111, 6),
        # 7-bit codes (from tab0 indices 4-11)
        (2, 2):  (0b0000100, 7),
        (9, 1):  (0b0000101, 7),
        (0, 4):  (0b0000110, 7),
        (8, 1):  (0b0000111, 7),
        # 8-bit codes (from tab0 indices 28-35)
        (13, 1): (0b00100000, 8),
        (0, 6):  (0b00100001, 8),
        (12, 1): (0b00100010, 8),
        (11, 1): (0b00100011, 8),
        (3, 2):  (0b00100100, 8),
        (1, 3):  (0b00100101, 8),
        (0, 5):  (0b00100110, 8),
        (10, 1): (0b00100111, 8),
        # 10-bit codes (from tab1)
        (16, 1): (0b0000001000, 10),
        (5, 2):  (0b0000001001, 10),
        (0, 7):  (0b0000001010, 10),
        (2, 3):  (0b0000001011, 10),
        (1, 4):  (0b0000001100, 10),
        (15, 1): (0b0000001101, 10),
        (14, 1): (0b0000001110, 10),
        (4, 2):  (0b0000001111, 10),
        # 12-bit codes (from tab2)
        (0, 11): (0b000000010000, 12),
        (8, 2):  (0b000000010001, 12),
        (4, 3):  (0b000000010010, 12),
        (0, 10): (0b000000010011, 12),
        (2, 4):  (0b000000010100, 12),
        (7, 2):  (0b000000010101, 12),
        (21, 1): (0b000000010110, 12),
        (20, 1): (0b000000010111, 12),
        (0, 9):  (0b000000011000, 12),
        (19, 1): (0b000000011001, 12),
        (18, 1): (0b000000011010, 12),
        (1, 5):  (0b000000011011, 12),
        (3, 3):  (0b000000011100, 12),
        (0, 8):  (0b000000011101, 12),
        (6, 2):  (0b000000011110, 12),
        (17, 1): (0b000000011111, 12),
        # 13-bit codes (from tab3)
        (10, 2): (0b0000000010000, 13),
        (9, 2):  (0b0000000010001, 13),
        (5, 3):  (0b0000000010010, 13),
        (3, 4):  (0b0000000010011, 13),
        (2, 5):  (0b0000000010100, 13),
        (1, 7):  (0b0000000010101, 13),
        (1, 6):  (0b0000000010110, 13),
        (0, 15): (0b0000000010111, 13),
        (0, 14): (0b0000000011000, 13),
        (0, 13): (0b0000000011001, 13),
        (0, 12): (0b0000000011010, 13),
        (26, 1): (0b0000000011011, 13),
        (25, 1): (0b0000000011100, 13),
        (24, 1): (0b0000000011101, 13),
        (23, 1): (0b0000000011110, 13),
        (22, 1): (0b0000000011111, 13),
    }

    run = 0
    for i in range(1, 64):
        level = int(coeffs[i])
        if level == 0:
            run += 1
            continue

        abs_level = abs(level)
        sign_bit = 1 if level < 0 else 0

        # Try VLC table first
        key = (run, abs_level)
        if key in TABLE_B14_NEXT:
            code, length = TABLE_B14_NEXT[key]
            bw.write_bits(code, length)
            bw.write_bits(sign_bit, 1)
        else:
            # Use escape code: 000001 (6 bits) + run (6 bits) + signed level (12 bits)
            bw.write_bits(0b000001, 6)
            bw.write_bits(run, 6)
            bw.write_bits(level & 0xFFF, 12)  # Two's complement 12-bit

        run = 0

    # EOB: "10" (2 bits)
    bw.write_bits(0b10, 2)
    return bw


def quantize_block_intra(block_pixels, qscale, quant_matrix_raster, dc_pred, is_luma):
    """
    Forward DCT + quantize + encode a single 8x8 intra block, MPEG-2 compliant.

    Args:
        block_pixels: 8x8 numpy array, pixel values 0-255
        qscale: quantizer scale (even int, e.g. 4 for qsc_code=2 with linear QST)
        quant_matrix_raster: 8x8 default intra quantization matrix (raster order)
        dc_pred: current DC prediction value
        is_luma: True for Y blocks, False for Cb/Cr

    Returns:
        (BitWriter with encoded bits, new_dc_pred)
    """
    # Forward DCT (scipy unnormalized type-II)
    Y = dctn(block_pixels.astype(np.float64), type=2, norm=None, axes=(0, 1))

    # Apply MPEG-2 normalization: F[u,v] = C(u)*C(v) * Y[u,v] / 16
    # where C(0) = 1/sqrt(2), C(k>0) = 1
    Cu = np.ones(8, dtype=np.float64)
    Cu[0] = 1.0 / np.sqrt(2.0)
    C_matrix = np.outer(Cu, Cu)
    F = C_matrix * Y / 16.0

    # DC coefficient: DC_value = round(F[0,0] / 8) for intra_dc_precision=0
    dc_value = int(np.round(F[0, 0] / 8.0))

    # AC quantization in raster order
    Q_raster = np.zeros((8, 8), dtype=np.int32)
    for u in range(8):
        for v in range(8):
            if u == 0 and v == 0:
                continue
            raw = F[u, v] * 16.0 / (qscale * quant_matrix_raster[u, v])
            q = int(np.sign(raw) * int(np.abs(raw) + 0.5))
            Q_raster[u, v] = max(-2047, min(2047, q))

    # Zigzag reorder for VLC encoding
    zz = np.zeros(64, dtype=np.int32)
    zz[0] = dc_value
    for i in range(1, 64):
        r = ZIGZAG_ORDER[i] // 8
        c = ZIGZAG_ORDER[i] % 8
        zz[i] = Q_raster[r, c]

    # Encode DC differential
    dc_diff = dc_value - dc_pred
    bw = BitWriter()

    dc_bw = encode_dc_diff(dc_diff, is_luma)
    for b in dc_bw.data:
        bw.write_bits(b, 8)
    if dc_bw.bit_pos > 0:
        bw.write_bits(dc_bw.byte, dc_bw.bit_pos)

    # Encode AC coefficients
    ac_bw = encode_ac_coefficients(zz)
    for b in ac_bw.data:
        bw.write_bits(b, 8)
    if ac_bw.bit_pos > 0:
        bw.write_bits(ac_bw.byte, ac_bw.bit_pos)

    return bw, dc_value


def encode_image_to_ipu(image_path, width, height, qscale_code=2):
    """
    Encode a PNG image into IPU frame data.

    Args:
        image_path: Path to PNG image
        width, height: Target dimensions
        qscale_code: Quantizer scale code (1-31). Higher = more compression.

    Returns:
        bytes: IPU frame data (byte0=0x00 + macroblock bitstream, padded to 16 bytes)
    """
    # Convert image to raw YUV420P using ffmpeg
    with tempfile.NamedTemporaryFile(suffix='.yuv', delete=False) as tmp:
        yuv_path = tmp.name

    try:
        result = subprocess.run([
            'ffmpeg', '-y', '-i', str(image_path),
            '-vf', f'scale={width}:{height}',
            '-pix_fmt', 'yuv420p',
            '-f', 'rawvideo', yuv_path
        ], capture_output=True, text=True)

        if not os.path.exists(yuv_path) or os.path.getsize(yuv_path) == 0:
            raise RuntimeError(f"Failed to convert image to YUV: {result.stderr}")

        with open(yuv_path, 'rb') as f:
            yuv_data = f.read()
    finally:
        if os.path.exists(yuv_path):
            os.unlink(yuv_path)

    # Parse YUV420P planes
    Y = np.frombuffer(yuv_data[:width * height], dtype=np.uint8).reshape(height, width)
    Cb = np.frombuffer(yuv_data[width * height:width * height + (width // 2) * (height // 2)],
                       dtype=np.uint8).reshape(height // 2, width // 2)
    Cr = np.frombuffer(yuv_data[width * height + (width // 2) * (height // 2):],
                       dtype=np.uint8).reshape(height // 2, width // 2)

    mb_w = width // 16
    mb_h = height // 16
    total_mbs = mb_w * mb_h

    # Linear quantizer scale
    qscale = qscale_code * 2

    # DC predictors (reset at start of picture)
    dc_pred = [128, 128, 128]  # Y, Cb, Cr (128 for intra_dc_precision=0)

    bw = BitWriter()

    for mb_idx in range(total_mbs):
        # Column-major order: MBs go top-to-bottom, then left-to-right
        mb_col = mb_idx // mb_h
        mb_row = mb_idx % mb_h

        # Macroblock type
        if mb_idx == 0:
            # First macroblock: type only (no MBA in IPU IDEC format)
            # Use Intra + Quant to set initial quantizer
            bw.write_bits(0b01, 2)  # Intra + Quant
            bw.write_bits(qscale_code, 5)
        else:
            # Subsequent macroblocks: MBA first
            bw.write_bits(1, 1)  # MBA = 1

            # Macroblock type: Intra (no quant, use inherited qscale)
            bw.write_bits(1, 1)  # Intra only

        # Extract 16x16 macroblock pixels
        y0 = mb_row * 16
        x0 = mb_col * 16
        cy0 = mb_row * 8
        cx0 = mb_col * 8

        # 4 luma blocks (8x8 each), 1 Cb block, 1 Cr block
        blocks = [
            Y[y0:y0 + 8, x0:x0 + 8],          # Y top-left
            Y[y0:y0 + 8, x0 + 8:x0 + 16],     # Y top-right
            Y[y0 + 8:y0 + 16, x0:x0 + 8],      # Y bottom-left
            Y[y0 + 8:y0 + 16, x0 + 8:x0 + 16], # Y bottom-right
            Cb[cy0:cy0 + 8, cx0:cx0 + 8],       # Cb
            Cr[cy0:cy0 + 8, cx0:cx0 + 8],       # Cr
        ]

        for blk_idx, block in enumerate(blocks):
            is_luma = blk_idx < 4
            cc = 0 if is_luma else (1 if blk_idx == 4 else 2)

            # DCT + quantize + encode block
            block_bw, new_dc = quantize_block_intra(
                block, qscale, DEFAULT_INTRA_MATRIX, dc_pred[cc], is_luma
            )
            dc_pred[cc] = new_dc

            # Append block bits
            for b in block_bw.data:
                bw.write_bits(b, 8)
            if block_bw.bit_pos > 0:
                bw.write_bits(block_bw.byte, block_bw.bit_pos)

    # Build frame data: byte0 (CTRL=0x00) + macroblock bitstream
    bw.align_byte()
    mb_bytes = bw.get_bytes()

    frame = bytearray([0x00])  # CTRL byte
    frame.extend(mb_bytes)

    # End-of-bitstream start code (00 00 01 B0): present at the end of every
    # original frame; the game's IPU player stalls without it
    frame.extend(b'\x00\x00\x01\xb0')

    # Pad to multiple of 16 bytes
    while len(frame) % 16 != 0:
        frame.append(0x00)

    return bytes(frame)


# ============================================================================
#  CLI Commands
# ============================================================================

def cmd_info(args):
    rsv = RSVFile(args.input)
    rsv.info()


def cmd_extract(args):
    rsv = RSVFile(args.input)
    out_dir = Path(args.output_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    print(f"Extracting {rsv.num_frames} frames from {args.input}...")
    print(f"Resolution: {rsv.width}x{rsv.height}, FPS: {rsv.fps}")

    for i in range(rsv.num_frames):
        png_path = out_dir / f"frame_{i:05d}.png"
        try:
            decode_frame_to_png(rsv.frame_data[i], rsv.width, rsv.height, str(png_path))
            if (i + 1) % 100 == 0 or i == rsv.num_frames - 1:
                print(f"  [{i + 1}/{rsv.num_frames}] frames extracted")
        except Exception as e:
            print(f"  WARNING: Frame {i} failed: {e}")


def cmd_replace(args):
    rsv = RSVFile(args.input)

    replacements = {}
    if args.frames:
        for frame_spec in args.frames:
            parts = frame_spec.split('=')
            if len(parts) != 2:
                print(f"ERROR: Invalid frame spec '{frame_spec}'. Use: FRAME_NUM=image.png")
                sys.exit(1)
            frame_idx = int(parts[0])
            image_path = parts[1]
            if not os.path.exists(image_path):
                print(f"ERROR: Image not found: {image_path}")
                sys.exit(1)
            replacements[frame_idx] = image_path

    if args.replace_all:
        if not os.path.exists(args.replace_all):
            print(f"ERROR: Image not found: {args.replace_all}")
            sys.exit(1)
        for i in range(rsv.num_frames):
            replacements[i] = args.replace_all

    if not replacements:
        print("ERROR: No replacements specified. Use --frame or --replace-all")
        sys.exit(1)

    print(f"Replacing {len(replacements)} frame(s)...")

    # Encode replacement frames
    qscale = args.qscale if hasattr(args, 'qscale') and args.qscale else 2

    for frame_idx, image_path in replacements.items():
        if frame_idx < 0 or frame_idx >= rsv.num_frames:
            print(f"  WARNING: Frame {frame_idx} out of range (0-{rsv.num_frames - 1}), skipping")
            continue
        print(f"  Encoding frame {frame_idx} from {image_path}...")
        new_data = encode_image_to_ipu(image_path, rsv.width, rsv.height, qscale)
        rsv.frame_data[frame_idx] = new_data

    rsv.save(args.output)
    print(f"Saved to {args.output}")


def main():
    parser = argparse.ArgumentParser(
        description="RSV Tool - Extract, replace, and rebuild Buzz! PS2 RSV video files"
    )
    subparsers = parser.add_subparsers(dest='command')

    # info
    p_info = subparsers.add_parser('info', help='Show RSV file information')
    p_info.add_argument('input', help='Input RSV file')

    # extract
    p_extract = subparsers.add_parser('extract', help='Extract frames as PNG images')
    p_extract.add_argument('input', help='Input RSV file')
    p_extract.add_argument('output_dir', help='Output directory for PNG files')

    # replace
    p_replace = subparsers.add_parser('replace', help='Replace frames in RSV file')
    p_replace.add_argument('input', help='Input RSV file')
    p_replace.add_argument('output', help='Output RSV file')
    p_replace.add_argument('--frame', dest='frames', action='append', metavar='NUM=image.png',
                           help='Replace frame NUM with image.png (can use multiple times)')
    p_replace.add_argument('--replace-all', metavar='image.png',
                           help='Replace ALL frames with the same image')
    p_replace.add_argument('--qscale', type=int, default=2,
                           help='Quantizer scale (1-31, lower=better quality, default=2)')

    args = parser.parse_args()

    if args.command == 'info':
        cmd_info(args)
    elif args.command == 'extract':
        cmd_extract(args)
    elif args.command == 'replace':
        cmd_replace(args)
    else:
        parser.print_help()


if __name__ == '__main__':
    main()
