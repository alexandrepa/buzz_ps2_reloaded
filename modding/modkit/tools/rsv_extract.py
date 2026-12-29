#!/usr/bin/env python3
"""
RSV Frame Extractor - Pure Python IPU MPEG-1/2 I-frame decoder.

Decodes PS2 IPU IDEC macroblock data directly without relying on ffmpeg.
Supports both MPEG-2 mode (CTRL=0x00, pics001) and MPEG-1 mode
(CTRL=0xC0, video clips) with non-linear quantizer scale.

Usage:
  python3 rsv_extract.py <input.rsv> <output_dir> [--frames N] [--start S]
"""
 
import struct
import sys
import os
import argparse
import numpy as np
from pathlib import Path
from PIL import Image
 
 
# ============================================================================
#  Bit Reader - reads individual bits from a byte stream
# ============================================================================
 
class BitReader:
    """Read bits from a byte array, MSB first."""
 
    def __init__(self, data):
        self.data = data
        self.byte_pos = 0
        self.bit_pos = 0  # 0-7, 0 = MSB
 
    def read_bits(self, n):
        """Read n bits and return as integer."""
        value = 0
        for _ in range(n):
            if self.byte_pos >= len(self.data):
                raise EOFError("End of bitstream")
            bit = (self.data[self.byte_pos] >> (7 - self.bit_pos)) & 1
            value = (value << 1) | bit
            self.bit_pos += 1
            if self.bit_pos == 8:
                self.bit_pos = 0
                self.byte_pos += 1
        return value
 
    def peek_bits(self, n):
        """Peek at n bits without consuming them."""
        saved_byte = self.byte_pos
        saved_bit = self.bit_pos
        value = self.read_bits(n)
        self.byte_pos = saved_byte
        self.bit_pos = saved_bit
        return value
 
    @property
    def bits_read(self):
        return self.byte_pos * 8 + self.bit_pos
 
 
# ============================================================================
#  VLC Decode Tables
# ============================================================================
 
# Luma DC size table (Table B-12): code -> size
# Built as prefix tree: list of (prefix_bits, prefix_len, dc_size)
LUMA_DC_VLC = [
    (0b100, 3, 0),
    (0b00, 2, 1),
    (0b01, 2, 2),
    (0b101, 3, 3),
    (0b110, 3, 4),
    (0b1110, 4, 5),
    (0b11110, 5, 6),
    (0b111110, 6, 7),
    (0b1111110, 7, 8),
    (0b11111110, 8, 9),
    (0b111111110, 9, 10),
    (0b111111111, 9, 11),   # PS2 IPU uses 9-bit code (not MPEG-2 standard 10-bit)
]

# Chroma DC size table (Table B-13)
CHROMA_DC_VLC = [
    (0b00, 2, 0),
    (0b01, 2, 1),
    (0b10, 2, 2),
    (0b110, 3, 3),
    (0b1110, 4, 4),
    (0b11110, 5, 5),
    (0b111110, 6, 6),
    (0b1111110, 7, 7),
    (0b11111110, 8, 8),
    (0b111111110, 9, 9),
    (0b1111111110, 10, 10),
    (0b1111111111, 10, 11),  # PS2 IPU uses 10-bit code (not MPEG-2 standard 11-bit)
]
 
# AC VLC Table B-14 "next" codes (from PCSX2 DCTtabSet)
# Format: (code, length, run, level)
# Sign bit is read separately after the code
AC_VLC_TABLE = [
    # 2-bit
    (0b10, 2, 'EOB', 0),
    (0b11, 2, 0, 1),
    # 3-bit
    (0b011, 3, 1, 1),
    # 4-bit
    (0b0100, 4, 0, 2),
    (0b0101, 4, 2, 1),
    # 5-bit
    (0b00101, 5, 0, 3),
    (0b00110, 5, 4, 1),
    (0b00111, 5, 3, 1),
    # 6-bit
    (0b000100, 6, 7, 1),
    (0b000101, 6, 6, 1),
    (0b000110, 6, 1, 2),
    (0b000111, 6, 5, 1),
    # 7-bit
    (0b0000100, 7, 2, 2),
    (0b0000101, 7, 9, 1),
    (0b0000110, 7, 0, 4),
    (0b0000111, 7, 8, 1),
    # 8-bit
    (0b00100000, 8, 13, 1),
    (0b00100001, 8, 0, 6),
    (0b00100010, 8, 12, 1),
    (0b00100011, 8, 11, 1),
    (0b00100100, 8, 3, 2),
    (0b00100101, 8, 1, 3),
    (0b00100110, 8, 0, 5),
    (0b00100111, 8, 10, 1),
    # 10-bit
    (0b0000001000, 10, 16, 1),
    (0b0000001001, 10, 5, 2),
    (0b0000001010, 10, 0, 7),
    (0b0000001011, 10, 2, 3),
    (0b0000001100, 10, 1, 4),
    (0b0000001101, 10, 15, 1),
    (0b0000001110, 10, 14, 1),
    (0b0000001111, 10, 4, 2),
    # 12-bit
    (0b000000010000, 12, 0, 11),
    (0b000000010001, 12, 8, 2),
    (0b000000010010, 12, 4, 3),
    (0b000000010011, 12, 0, 10),
    (0b000000010100, 12, 2, 4),
    (0b000000010101, 12, 7, 2),
    (0b000000010110, 12, 21, 1),
    (0b000000010111, 12, 20, 1),
    (0b000000011000, 12, 0, 9),
    (0b000000011001, 12, 19, 1),
    (0b000000011010, 12, 18, 1),
    (0b000000011011, 12, 1, 5),
    (0b000000011100, 12, 3, 3),
    (0b000000011101, 12, 0, 8),
    (0b000000011110, 12, 6, 2),
    (0b000000011111, 12, 17, 1),
    # 13-bit
    (0b0000000010000, 13, 10, 2),
    (0b0000000010001, 13, 9, 2),
    (0b0000000010010, 13, 5, 3),
    (0b0000000010011, 13, 3, 4),
    (0b0000000010100, 13, 2, 5),
    (0b0000000010101, 13, 1, 7),
    (0b0000000010110, 13, 1, 6),
    (0b0000000010111, 13, 0, 15),
    (0b0000000011000, 13, 0, 14),
    (0b0000000011001, 13, 0, 13),
    (0b0000000011010, 13, 0, 12),
    (0b0000000011011, 13, 26, 1),
    (0b0000000011100, 13, 25, 1),
    (0b0000000011101, 13, 24, 1),
    (0b0000000011110, 13, 23, 1),
    (0b0000000011111, 13, 22, 1),
    # 14-bit (PCSX2 tab4: codes 00000000010000 ... 00000000011111)
    (0b00000000010000, 14, 0, 31),
    (0b00000000010001, 14, 0, 30),
    (0b00000000010010, 14, 0, 29),
    (0b00000000010011, 14, 0, 28),
    (0b00000000010100, 14, 0, 27),
    (0b00000000010101, 14, 0, 26),
    (0b00000000010110, 14, 0, 25),
    (0b00000000010111, 14, 0, 24),
    (0b00000000011000, 14, 0, 23),
    (0b00000000011001, 14, 0, 22),
    (0b00000000011010, 14, 0, 21),
    (0b00000000011011, 14, 0, 20),
    (0b00000000011100, 14, 0, 19),
    (0b00000000011101, 14, 0, 18),
    (0b00000000011110, 14, 0, 17),
    (0b00000000011111, 14, 0, 16),
    # 15-bit (PCSX2 tab5: codes 000000000010000 ... 000000000011111)
    (0b000000000010000, 15, 0, 40),
    (0b000000000010001, 15, 0, 39),
    (0b000000000010010, 15, 0, 38),
    (0b000000000010011, 15, 0, 37),
    (0b000000000010100, 15, 0, 36),
    (0b000000000010101, 15, 0, 35),
    (0b000000000010110, 15, 0, 34),
    (0b000000000010111, 15, 0, 33),
    (0b000000000011000, 15, 0, 32),
    (0b000000000011001, 15, 1, 14),
    (0b000000000011010, 15, 1, 13),
    (0b000000000011011, 15, 1, 12),
    (0b000000000011100, 15, 1, 11),
    (0b000000000011101, 15, 1, 10),
    (0b000000000011110, 15, 1, 9),
    (0b000000000011111, 15, 1, 8),
    # 16-bit (PCSX2 tab6: codes 0000000000010000 ... 0000000000011111)
    (0b0000000000010000, 16, 1, 18),
    (0b0000000000010001, 16, 1, 17),
    (0b0000000000010010, 16, 1, 16),
    (0b0000000000010011, 16, 1, 15),
    (0b0000000000010100, 16, 6, 3),
    (0b0000000000010101, 16, 16, 2),
    (0b0000000000010110, 16, 15, 2),
    (0b0000000000010111, 16, 14, 2),
    (0b0000000000011000, 16, 13, 2),
    (0b0000000000011001, 16, 12, 2),
    (0b0000000000011010, 16, 11, 2),
    (0b0000000000011011, 16, 31, 1),
    (0b0000000000011100, 16, 30, 1),
    (0b0000000000011101, 16, 29, 1),
    (0b0000000000011110, 16, 28, 1),
    (0b0000000000011111, 16, 27, 1),
]
 
# MBA VLC table (Table B-1)
MBA_VLC = [
    (0b1, 1, 1),
    (0b011, 3, 2),
    (0b010, 3, 3),
    (0b0011, 4, 4),
    (0b0010, 4, 5),
    (0b00011, 5, 6),
    (0b00010, 5, 7),
    (0b0000111, 7, 8),
    (0b0000110, 7, 9),
    (0b00001011, 8, 10),
    (0b00001010, 8, 11),
    (0b00001001, 8, 12),
    (0b00001000, 8, 13),
    (0b00000111, 8, 14),
    (0b00000110, 8, 15),
    (0b0000010111, 10, 16),
    (0b0000010110, 10, 17),
    (0b0000010101, 10, 18),
    (0b0000010100, 10, 19),
    (0b0000010011, 10, 20),
    (0b0000010010, 10, 21),
    (0b00000100011, 11, 22),
    (0b00000100010, 11, 23),
    (0b00000100001, 11, 24),
    (0b00000100000, 11, 25),
    (0b00000011111, 11, 26),
    (0b00000011110, 11, 27),
    (0b00000011101, 11, 28),
    (0b00000011100, 11, 29),
    (0b00000011011, 11, 30),
    (0b00000011010, 11, 31),
    (0b00000011001, 11, 32),
    (0b00000011000, 11, 33),
]
# MBA stuffing: 00000001111 (11 bits) - skip
# MBA escape: 00000001000 (11 bits) - add 33
 
# I-frame macroblock type VLC (Table B-2)
# 1 -> Intra (no quant)
# 01 -> Intra + Quant
 
 
# ============================================================================
#  VLC Decoder Functions
# ============================================================================
 
def build_vlc_tree(vlc_list):
    """Build a prefix tree for VLC decoding.
 
    Each entry in vlc_list is (code, length, *values).
    Returns a dict mapping (code, length) -> values for lookup.
    """
    tree = {}
    for entry in vlc_list:
        code, length = entry[0], entry[1]
        values = entry[2:]
        tree[(code, length)] = values
    return tree
 
 
def decode_vlc(br, vlc_list, max_bits=16):
    """Decode a VLC code from the bitstream.
 
    Tries each entry in vlc_list, sorted by code length.
    Returns the matched entry's values.
    """
    # Sort by length for efficiency
    sorted_vlc = sorted(vlc_list, key=lambda x: x[1])
 
    # Group by length
    by_length = {}
    for entry in sorted_vlc:
        length = entry[1]
        if length not in by_length:
            by_length[length] = []
        by_length[length].append(entry)
 
    # Try each length
    bits_so_far = 0
    value_so_far = 0
 
    for length in sorted(by_length.keys()):
        # Read additional bits needed
        additional = length - bits_so_far
        if additional > 0:
            new_bits = br.read_bits(additional)
            value_so_far = (value_so_far << additional) | new_bits
            bits_so_far = length
 
        # Check against all codes of this length
        for entry in by_length[length]:
            code = entry[0]
            if value_so_far == code:
                return entry[2:]
 
    raise ValueError(f"No matching VLC code found (bits: {value_so_far:0{bits_so_far}b})")
 
 
def decode_dc_size(br, is_luma):
    """Decode DC coefficient size using VLC."""
    table = LUMA_DC_VLC if is_luma else CHROMA_DC_VLC
    result = decode_vlc(br, [(code, length, size) for code, length, size in table])
    return result[0]
 
 
def decode_dc_diff(br, is_luma):
    """Decode DC coefficient differential."""
    dc_size = decode_dc_size(br, is_luma)
    if dc_size == 0:
        return 0
 
    value = br.read_bits(dc_size)
    # If MSB is 0, it's negative: diff = value - (2^size - 1)
    if value >> (dc_size - 1) == 0:
        diff = value - ((1 << dc_size) - 1)
    else:
        diff = value
    return diff
 
 
def decode_ac_block(br):
    """Decode AC coefficients for one 8x8 block using Table B-14.
 
    Returns a list of 63 AC coefficients (zigzag order, indices 1-63).
    """
    coeffs = [0] * 64  # index 0 is DC (not used here), 1-63 are AC
    pos = 1  # Start at AC coefficient 1
 
    while True:
        # Try to match a VLC code
        # First check for escape code: 000001 (6 bits)
        peek = br.peek_bits(6)
 
        if peek == 0b000001:
            # Escape code
            br.read_bits(6)  # consume escape
            run = br.read_bits(6)
            pos += run
            # PCSX2: if i >= 64, block done WITHOUT reading 12-bit level
            if pos >= 64:
                return coeffs[1:]
            level_raw = br.read_bits(12)
            if level_raw >= 2048:
                level = level_raw - 4096
            else:
                level = level_raw
            coeffs[pos] = level
            pos += 1
        else:
            # Try VLC table
            matched = False
            for code, length, run, level in AC_VLC_TABLE:
                if length > 16:
                    continue
                peek_val = br.peek_bits(length)
                if peek_val == code:
                    br.read_bits(length)  # consume

                    if run == 'EOB':
                        return coeffs[1:]

                    pos += run
                    # PCSX2: if i >= 64, block done WITHOUT reading sign bit
                    if pos >= 64:
                        return coeffs[1:]
                    sign = br.read_bits(1)
                    actual_level = -level if sign else level
                    coeffs[pos] = actual_level
                    pos += 1
                    matched = True
                    break

            if not matched:
                raise ValueError(f"No matching AC VLC code at bit position {br.bits_read}")
 
    return coeffs[1:]  # Return 63 AC coefficients
 
 
# ============================================================================
#  Optimized VLC Decoder using lookup tables
# ============================================================================
 
class FastVLCDecoder:
    """Pre-built lookup table for fast VLC decoding."""
 
    def __init__(self):
        # Build AC lookup table: peek N bits -> (code_length, run, level)
        # Max AC code length is 16 bits (PCSX2 tab6), so peek 16 bits
        self.ac_max_bits = 16
        # Table: for each possible 16-bit value, store the match
        self.ac_table = [None] * (1 << self.ac_max_bits)
 
        for code, length, run, level in AC_VLC_TABLE:
            # Fill all entries that start with this code
            suffix_bits = self.ac_max_bits - length
            base = code << suffix_bits
            for suffix in range(1 << suffix_bits):
                entry_idx = base | suffix
                if self.ac_table[entry_idx] is None or self.ac_table[entry_idx][0] > length:
                    self.ac_table[entry_idx] = (length, run, level)
 
        # Escape code: 000001 (6 bits)
        escape_base = 0b000001 << (self.ac_max_bits - 6)
        for suffix in range(1 << (self.ac_max_bits - 6)):
            entry_idx = escape_base | suffix
            self.ac_table[entry_idx] = (6, 'ESCAPE', 0)
 
        # Build DC lookup tables similarly
        self.luma_dc_max = 9   # PS2 IPU: max luma DC code is 9 bits
        self.luma_dc_table = [None] * (1 << self.luma_dc_max)
        for code, length, size in LUMA_DC_VLC:
            if length <= self.luma_dc_max:
                suffix_bits = self.luma_dc_max - length
                base = code << suffix_bits
                for suffix in range(1 << suffix_bits):
                    idx = base | suffix
                    if self.luma_dc_table[idx] is None or self.luma_dc_table[idx][0] > length:
                        self.luma_dc_table[idx] = (length, size)
 
        self.chroma_dc_max = 10  # PS2 IPU: max chroma DC code is 10 bits
        self.chroma_dc_table = [None] * (1 << self.chroma_dc_max)
        for code, length, size in CHROMA_DC_VLC:
            if length <= self.chroma_dc_max:
                suffix_bits = self.chroma_dc_max - length
                base = code << suffix_bits
                for suffix in range(1 << suffix_bits):
                    idx = base | suffix
                    if self.chroma_dc_table[idx] is None or self.chroma_dc_table[idx][0] > length:
                        self.chroma_dc_table[idx] = (length, size)
 
    def decode_dc_size(self, br, is_luma):
        if is_luma:
            peek = br.peek_bits(self.luma_dc_max)
            entry = self.luma_dc_table[peek]
            if entry is None:
                raise ValueError(f"Invalid luma DC VLC at bit {br.bits_read}")
            br.read_bits(entry[0])
            return entry[1]
        else:
            peek = br.peek_bits(self.chroma_dc_max)
            entry = self.chroma_dc_table[peek]
            if entry is None:
                raise ValueError(f"Invalid chroma DC VLC at bit {br.bits_read}")
            br.read_bits(entry[0])
            return entry[1]
 
    def decode_dc_diff(self, br, is_luma):
        dc_size = self.decode_dc_size(br, is_luma)
        if dc_size == 0:
            return 0
        value = br.read_bits(dc_size)
        if value >> (dc_size - 1) == 0:
            return value - ((1 << dc_size) - 1)
        return value
 
    def decode_ac_block(self, br, mpeg1=False):
        """Decode all AC coefficients for one 8x8 block. Returns 63 values.

        For MPEG-1 mode, escape codes use 8-bit level with extension
        instead of 12-bit signed level.
        """
        coeffs = [0] * 63
        pos = 0  # 0..62 maps to zigzag positions 1..63

        while True:
            peek = br.peek_bits(self.ac_max_bits)

            # PCSX2: code < 16 → implicit end of block (no valid VLC)
            if peek < 16:
                return coeffs

            entry = self.ac_table[peek]

            if entry is None:
                raise ValueError(f"Invalid AC VLC at bit {br.bits_read}, peek={peek:016b}")

            length, run, level = entry
            br.read_bits(length)

            if run == 'EOB':
                return coeffs

            if run == 'ESCAPE':
                run = br.read_bits(6)
                pos += run
                if pos >= 63:
                    return coeffs

                if mpeg1:
                    # MPEG-1 escape: 8-bit signed level with extension
                    # PCSX2: val = SBITS(8); if (!(val & 0x7f)) val = GETBITS(8) + 2*val;
                    raw = br.read_bits(8)
                    if raw >= 128:
                        val = raw - 256  # sign extend to signed
                    else:
                        val = raw
                    if (val & 0x7F) == 0:  # val is 0 or -128
                        ext = br.read_bits(8)
                        val = ext + 2 * val
                else:
                    # MPEG-2 escape: 12-bit signed level
                    raw = br.read_bits(12)
                    val = raw - 4096 if raw >= 2048 else raw

                coeffs[pos] = val
                pos += 1
            else:
                pos += run
                if pos >= 63:
                    return coeffs
                sign = br.read_bits(1)
                actual_level = -level if sign else level
                coeffs[pos] = actual_level
                pos += 1
 
 
# ============================================================================
#  Inverse Quantization + IDCT
# ============================================================================
 
# Default MPEG-2 intra quantization matrix (raster order)
DEFAULT_INTRA_MATRIX = np.array([
     8, 16, 19, 22, 26, 27, 29, 34,
    16, 16, 22, 24, 27, 29, 34, 37,
    19, 22, 26, 27, 29, 34, 34, 38,
    22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48,
    26, 27, 29, 32, 35, 40, 48, 58,
    26, 27, 29, 34, 38, 46, 56, 69,
    27, 29, 35, 38, 46, 56, 69, 83
], dtype=np.int32).reshape(8, 8)
 
# Standard zigzag scan order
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
 
 
# Non-linear quantizer scale table (from PCSX2 IPU.cpp)
# Used when QST=1 (MPEG-1 mode with CTRL=0xC0)
NON_LINEAR_QUANTIZER_SCALE = [
     0,  1,  2,  3,  4,  5,  6,  7,
     8, 10, 12, 14, 16, 18, 20, 22,
    24, 28, 32, 36, 40, 44, 48, 52,
    56, 64, 72, 80, 88, 96, 104, 112
]


def inverse_quantize_intra(dc_value, ac_coeffs, qscale, quant_matrix, idp=0, mpeg1=False):
    """
    Inverse quantize an 8x8 intra block.

    Follows PCSX2's slice_intra_DCT / get_intra_block exactly.
    DC: DCTblock[0] = dc_pred << (3 - intra_dc_precision)
    AC: val = (level * quantizer_scale * W[i]) >> 4
        MPEG-1 adds oddification: (val-1)|1 for val>=0, val|1 for val<0

    Args:
        dc_value: Reconstructed DC prediction value
        ac_coeffs: 63 AC coefficients in zigzag order (raw VLC levels with sign)
        qscale: Quantizer scale (from IDEC QSC or per-MB QSC code)
        quant_matrix: 8x8 intra quantization matrix (raster order)
        idp: Intra DC precision (0-3)
        mpeg1: True for MPEG-1 mode (oddification)

    Returns:
        8x8 numpy array of reconstructed DCT coefficients (raster order)
    """
    # Build zigzag-ordered array
    zz = np.zeros(64, dtype=np.int32)
    zz[0] = dc_value
    zz[1:] = ac_coeffs

    # Dequantize: put into raster order
    F = np.zeros((8, 8), dtype=np.int32)

    for i in range(64):
        r = ZIGZAG_ORDER[i] // 8
        c = ZIGZAG_ORDER[i] % 8

        if i == 0:
            # DC: PCSX2: DCTblock[0] = dc_dct_pred[cc] << (3 - intra_dc_precision)
            F[r, c] = dc_value << (3 - idp)
        else:
            qf = zz[i]
            if qf != 0:
                # PCSX2 get_intra_block:
                # val = (level * quantizer_scale * quant_matrix[i]) >> 4
                val = (qf * qscale * quant_matrix[r, c]) >> 4

                if mpeg1:
                    # MPEG-1 oddification (PCSX2: val = (val + ~(val>>31)) | 1)
                    if val >= 0:
                        val = (val - 1) | 1
                    else:
                        val = val | 1

                # Saturate to [-2048, 2047]
                if (val + 2048) & ~4095:
                    val = (val >> 31) ^ 2047
                F[r, c] = val

    # Mismatch control (Section 7.4.4) - MPEG-2 only
    if not mpeg1:
        s = int(np.sum(F))
        if s % 2 == 0:
            if F[7, 7] % 2 == 0:
                F[7, 7] -= 1 if F[7, 7] > 0 else -1

    return F
 
 
def idct_8x8(F):
    """
    Apply 8x8 inverse DCT (MPEG-2 compliant).
 
    Uses the standard IDCT formula:
    f[y][x] = sum over u,v of: C(u)*C(v)*F[v][u]*cos((2x+1)*u*pi/16)*cos((2y+1)*v*pi/16) / 4
    where C(0) = 1/sqrt(2), C(k>0) = 1
    """
    from scipy.fftpack import idctn
 
    # MPEG-2 IDCT:
    # The relationship between the DCT coefficients F[u,v] and pixel values f[x,y] is:
    # f[x,y] = sum_u sum_v C(u)*C(v)/4 * F[u,v] * cos((2x+1)*u*pi/16) * cos((2y+1)*v*pi/16)
    #
    # scipy's idctn with norm=None gives:
    # y[k] = sum_n x[n] * 2 * cos(pi*(2*k+1)*n/(2*N))
    #
    # We need to undo the normalization applied during encoding:
    # Forward: F[u,v] = C(u)*C(v) * DCT(pixels) / 16
    # Inverse: pixels = 16 / (C(u)*C(v)) * IDCT(F[u,v])
    #
    # But we're working with the dequantized F values directly.
    # The IDCT is: pixel = (1/4) * sum C(u)*C(v)*F[u,v]*cos*cos
 
    # Apply MPEG-2 normalization factors
    Cu = np.ones(8, dtype=np.float64)
    Cu[0] = 1.0 / np.sqrt(2.0)
    C_matrix = np.outer(Cu, Cu)
 
    # Prepare for scipy IDCT
    # Forward was: F[u,v] = C(u)*C(v) * Y[u,v] / 16
    # where Y = dctn(pixels, type=2, norm=None)
    # So: Y[u,v] = F[u,v] * 16 / (C(u)*C(v))
    # And: pixels = idctn(Y, type=2, norm=None) / (2*N)^2 = idctn(Y) / 256
 
    Y = F.astype(np.float64) * 16.0 / C_matrix
    pixels = idctn(Y, type=2, norm=None, axes=(0, 1)) / 256.0
 
    return np.clip(np.round(pixels), 0, 255).astype(np.uint8)
 
 
# ============================================================================
#  IPU Frame Decoder
# ============================================================================
 
def decode_mba(br):
    """Decode MBA (Macroblock Address) increment using PCSX2's mba5/mba11 tables.

    Returns (mba_inc, is_end_of_slice):
      mba_inc: MBA increment (1 = adjacent, >1 = skip mba_inc-1 macroblocks)
      is_end_of_slice: True if end-of-slice detected
    """
    mba5 = [
        (6,5),(5,5),(4,4),(4,4),(3,4),(3,4),(2,3),(2,3),(2,3),(2,3),
        (1,3),(1,3),(1,3),(1,3),(0,1),(0,1),(0,1),(0,1),(0,1),(0,1),
        (0,1),(0,1),(0,1),(0,1),(0,1),(0,1),(0,1),(0,1),(0,1),(0,1),
    ]
    mba11 = [
        (33,11),(32,11),(31,11),(30,11),(29,11),(28,11),(27,11),(26,11),
        (25,11),(24,11),(23,11),(22,11),(21,10),(21,10),(20,10),(20,10),
        (19,10),(19,10),(18,10),(18,10),(17,10),(17,10),(16,10),(16,10),
        (15,8),(15,8),(15,8),(15,8),(15,8),(15,8),(15,8),(15,8),
        (14,8),(14,8),(14,8),(14,8),(14,8),(14,8),(14,8),(14,8),
        (13,8),(13,8),(13,8),(13,8),(13,8),(13,8),(13,8),(13,8),
        (12,8),(12,8),(12,8),(12,8),(12,8),(12,8),(12,8),(12,8),
        (11,8),(11,8),(11,8),(11,8),(11,8),(11,8),(11,8),(11,8),
        (10,8),(10,8),(10,8),(10,8),(10,8),(10,8),(10,8),(10,8),
        (9,7),(9,7),(9,7),(9,7),(9,7),(9,7),(9,7),(9,7),
        (9,7),(9,7),(9,7),(9,7),(9,7),(9,7),(9,7),(9,7),
        (8,7),(8,7),(8,7),(8,7),(8,7),(8,7),(8,7),(8,7),
        (8,7),(8,7),(8,7),(8,7),(8,7),(8,7),(8,7),(8,7),
    ]
    mba_count = 0
    while True:
        code = br.peek_bits(16)
        if code >= 0x1000:
            idx = br.peek_bits(5) - 2
            mba_val, mba_len = mba5[idx]
            br.read_bits(mba_len)
            return mba_count + mba_val + 1, False
        elif code >= 0x0300:
            idx = br.peek_bits(11) - 24
            mba_val, mba_len = mba11[idx]
            br.read_bits(mba_len)
            return mba_count + mba_val + 1, False
        else:
            peek11 = br.peek_bits(11)
            if peek11 == 8:   # macroblock_escape
                mba_count += 33
                br.read_bits(11)
                continue
            elif peek11 == 15:  # macroblock_stuffing
                br.read_bits(11)
                continue
            else:
                return 0, True  # end of slice


def decode_ipu_frame(frame_data, width, height):
    """
    Decode an IPU IDEC frame to a YUV420P image.

    Parses the CTRL byte (RSV_FORMAT.md §4) to determine decode parameters:
      CTRL byte bit layout:
        bits 7:6 → IDP (intra DC precision, 0-3)
        bit  4   → AS  (alternate scan)
        bit  3   → IVF (intra VLC format, Table B-15)
        bit  2   → QST (non-linear quantizer scale)
        bit  1   → MP1 (MPEG-1 mode)
        bit  0   → PCT (picture coding type)

    CTRL=0x00: IDP=0, MPEG-2, linear quantizer, MBA codes between MBs (pics001)
    CTRL=0xC0: IDP=3, MPEG-2, linear quantizer, sequential MBs (video clips)

    The game encodes macroblocks in column-major order (top-to-bottom,
    then left-to-right) rather than the standard MPEG-2 raster order.

    Args:
        frame_data: Raw frame bytes (CTRL byte + macroblock bitstream)
        width, height: Image dimensions (must be multiples of 16)

    Returns:
        (Y, Cb, Cr) numpy arrays
    """
    ctrl = frame_data[0]
    mb_data = frame_data[1:]

    # Parse CTRL byte → IPU_CTRL parameters (RSV_FORMAT.md §4)
    idp   = (ctrl >> 6) & 0x03      # IDP: bits 7:6 → intra DC precision (0-3)
    # as_ = (ctrl >> 4) & 1         # AS:  bit 4  → alternate scan (unused, always 0)
    # ivf = (ctrl >> 3) & 1         # IVF: bit 3  → intra VLC format (unused, always 0)
    qst   = bool((ctrl >> 2) & 1)   # QST: bit 2  → non-linear quantizer scale
    mpeg1 = bool((ctrl >> 1) & 1)   # MP1: bit 1  → MPEG-1 mode

    br = BitReader(mb_data)
    vlc = FastVLCDecoder()

    mb_w = width // 16
    mb_h = height // 16
    total_mbs = mb_w * mb_h

    # Output planes
    Y_plane = np.full((height, width), 128, dtype=np.uint8)
    Cb_plane = np.full((height // 2, width // 2), 128, dtype=np.uint8)
    Cr_plane = np.full((height // 2, width // 2), 128, dtype=np.uint8)

    # DC prediction: PCSX2 inits to 128 << intra_dc_precision
    dc_pred_init = 128 << idp
    dc_pred = [dc_pred_init, dc_pred_init, dc_pred_init]  # Y, Cb, Cr

    # Initial quantizer_scale from IDEC command QSC=1
    # PCSX2 ipuIDEC: decoder.quantizer_scale = idec.QSC (NOT doubled)
    qscale = 1

    def decode_macroblock(mb_pos):
        nonlocal qscale
        # Column-major: MBs go top-to-bottom in each column, left-to-right
        mb_col = mb_pos // mb_h
        mb_row = mb_pos % mb_h

        # PCSX2 GetMacroblockModes for I_TYPE (MB_I table):
        #   UBITS(2)==0 ("00"): error/default → return 0, no bits consumed
        #   UBITS(2)==1 ("01"): MB_I[0] → INTRA+QUANT, consume 2 bits
        #   UBITS(2)==2 ("10"): MB_I[1] → INTRA, consume 1 bit
        #   UBITS(2)==3 ("11"): MB_I[1] → INTRA, consume 1 bit
        has_quant = False
        peek2 = br.peek_bits(2)
        if peek2 == 0:
            pass  # error/default, no bits consumed
        elif peek2 == 1:
            br.read_bits(2)  # "01" → INTRA + QUANT
            has_quant = True
        else:  # peek2 = 2 or 3
            br.read_bits(1)  # "1x" → INTRA only

        if has_quant:
            qscale_code = br.read_bits(5)
            if qst:
                # Non-linear quantizer scale (MPEG-1, QST=1)
                qscale = NON_LINEAR_QUANTIZER_SCALE[qscale_code]
            else:
                # Linear quantizer scale (MPEG-2, QST=0)
                qscale = qscale_code << 1

        y0 = mb_row * 16
        x0 = mb_col * 16
        cy0 = mb_row * 8
        cx0 = mb_col * 8

        for blk_idx in range(6):
            is_luma = blk_idx < 4
            cc = 0 if is_luma else (1 if blk_idx == 4 else 2)

            dc_diff = vlc.decode_dc_diff(br, is_luma)
            dc_pred[cc] += dc_diff

            ac_coeffs = vlc.decode_ac_block(br, mpeg1=mpeg1)

            F = inverse_quantize_intra(dc_pred[cc], ac_coeffs, qscale,
                                       DEFAULT_INTRA_MATRIX, idp=idp, mpeg1=mpeg1)
            pixels = idct_8x8(F)

            if is_luma:
                by = y0 + (blk_idx // 2) * 8
                bx = x0 + (blk_idx % 2) * 8
                Y_plane[by:by+8, bx:bx+8] = pixels
            elif blk_idx == 4:
                Cb_plane[cy0:cy0+8, cx0:cx0+8] = pixels
            else:
                Cr_plane[cy0:cy0+8, cx0:cx0+8] = pixels

    # IDP=0 (CTRL=0x00, pics001): MBA codes present between MBs
    # IDP>0 (CTRL=0xC0, video clips): no MBA codes, MBs packed sequentially
    use_mba = (idp == 0)

    if use_mba:
        # MBA-based decode: first MB direct, then MBA increment + MB alternating
        try:
            decode_macroblock(0)
            mb_pos = 1
            while mb_pos < total_mbs:
                mba_inc, is_end = decode_mba(br)
                if is_end:
                    break
                skip = mba_inc - 1
                if skip > 0:
                    mb_pos += skip
                    dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_pred_init
                if mb_pos >= total_mbs:
                    break
                decode_macroblock(mb_pos)
                mb_pos += 1
        except (ValueError, IndexError, EOFError):
            pass  # end of bitstream — remaining MBs stay gray
    else:
        # Sequential decode: MBs packed back-to-back, no MBA codes
        # PCSX2 calls IDEC once per MB, resetting both dc_pred and qscale each time
        for mb_pos in range(total_mbs):
            dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_pred_init
            qscale = 1  # quantizer_scale = IDEC.QSC = 1 on each IDEC call
            try:
                decode_macroblock(mb_pos)
            except (ValueError, IndexError, EOFError):
                break  # end of bitstream — remaining MBs stay gray

    return Y_plane, Cb_plane, Cr_plane
 
 
def yuv420_to_rgb(Y, Cb, Cr):
    """Convert YUV 4:2:0 to RGB using ITU-R BT.601."""
    height, width = Y.shape
 
    # Upsample chroma to full resolution
    Cb_full = np.repeat(np.repeat(Cb, 2, axis=0), 2, axis=1)
    Cr_full = np.repeat(np.repeat(Cr, 2, axis=0), 2, axis=1)
 
    # BT.601 conversion (MPEG-2 standard)
    Y_f = Y.astype(np.float64)
    Cb_f = Cb_full.astype(np.float64) - 128.0
    Cr_f = Cr_full.astype(np.float64) - 128.0
 
    R = Y_f + 1.402 * Cr_f
    G = Y_f - 0.344136 * Cb_f - 0.714136 * Cr_f
    B = Y_f + 1.772 * Cb_f
 
    R = np.clip(R, 0, 255).astype(np.uint8)
    G = np.clip(G, 0, 255).astype(np.uint8)
    B = np.clip(B, 0, 255).astype(np.uint8)
 
    return np.stack([R, G, B], axis=-1)
 
 
# ============================================================================
#  RSV File I/O
# ============================================================================
 
class RSVFile:
    """Parse RSV video container files."""
 
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.magic = f.read(4)
            assert self.magic == b'rsv1', f"Not an RSV file: magic={self.magic}"
            self.data_size = struct.unpack('<I', f.read(4))[0]
            self.width = struct.unpack('<H', f.read(2))[0]
            self.height = struct.unpack('<H', f.read(2))[0]
            self.num_frames = struct.unpack('<I', f.read(4))[0]
            self.fps = struct.unpack('<I', f.read(4))[0]
            f.read(8)  # reserved
 
            f.seek(0x20)
            self.frame_offsets = []
            for _ in range(self.num_frames):
                self.frame_offsets.append(struct.unpack('<I', f.read(4))[0])
 
            f.seek(0, 2)
            file_size = f.tell()
            self.frame_data = []
            for i in range(self.num_frames):
                start = self.frame_offsets[i]
                end = self.frame_offsets[i + 1] if i + 1 < self.num_frames else file_size
                f.seek(start)
                self.frame_data.append(f.read(end - start))
 
 
# ============================================================================
#  Main
# ============================================================================
 
def extract_frame(rsv, frame_idx, output_path):
    """Extract a single frame from RSV to PNG."""
    Y, Cb, Cr = decode_ipu_frame(rsv.frame_data[frame_idx], rsv.width, rsv.height)
    rgb = yuv420_to_rgb(Y, Cb, Cr)
    img = Image.fromarray(rgb, 'RGB')
    img.save(output_path)
 
 
def main():
    parser = argparse.ArgumentParser(description="RSV Frame Extractor - Pure Python IPU decoder")
    parser.add_argument('input', help='Input RSV file')
    parser.add_argument('output_dir', help='Output directory for PNG files')
    parser.add_argument('--frames', type=int, default=-1, help='Number of frames to extract (-1 = all)')
    parser.add_argument('--start', type=int, default=0, help='Starting frame index')
    parser.add_argument('--single', type=int, default=-1, help='Extract only this frame index')
    args = parser.parse_args()
 
    rsv = RSVFile(args.input)
    out_dir = Path(args.output_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
 
    print(f"RSV: {rsv.width}x{rsv.height}, {rsv.num_frames} frames, {rsv.fps} fps")
 
    if args.single >= 0:
        indices = [args.single]
    else:
        end = rsv.num_frames if args.frames < 0 else min(args.start + args.frames, rsv.num_frames)
        indices = range(args.start, end)
 
    for i in indices:
        png_path = out_dir / f"frame_{i:05d}.png"
        try:
            extract_frame(rsv, i, str(png_path))
            if (i + 1) % 50 == 0 or i == indices[-1] if isinstance(indices, range) else True:
                print(f"  [{i + 1}/{rsv.num_frames}] extracted")
        except Exception as e:
            print(f"  Frame {i} FAILED: {e}")
            import traceback
            traceback.print_exc()
            break
 
 
if __name__ == '__main__':
    main()
