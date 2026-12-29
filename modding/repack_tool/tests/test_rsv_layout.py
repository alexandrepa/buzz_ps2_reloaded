"""RSV writer must produce the layout the game engine expects.

Regression for the 2026-10-21 freeze: with an odd frame count (pics001.rsv has 405
frames) the offset table was not padded to 16 bytes, so every frame was misaligned
and every picture question froze. The engine computes the first frame position as
``(nframes * 4 + 0x2F) & ~0xF`` (RSV_OnHeaderLoaded, 0x2A63A0 in SCES_553.86) and
reads header byte 0x1C as flags (1 in every original file).
"""
import os
import struct
import sys
import tempfile

import pytest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "buzz_repack", "core", "_native"))
rsv_tool = pytest.importorskip("rsv_tool")


def _make_rsv(path, nframes, padding=0):
    first = (0x20 + nframes * 4 + 0xF) & ~0xF
    frames = [bytes([0, i % 251]) + b"\x00" * 13 + b"\xb0" for i in range(nframes)]  # 16 B each
    offs, o = [], first
    for fr in frames:
        offs.append(o)
        o += len(fr)
    hdr = b"rsv1" + struct.pack("<IHHII", o - 0x20, 320, 240, nframes, 25)
    hdr += b"\x00" * 8 + b"\x01\x00\x00\x00"
    body = hdr + b"".join(struct.pack("<I", x) for x in offs)
    body += b"\x00" * (first - len(body)) + b"".join(frames) + b"\x00" * padding
    with open(path, "wb") as f:
        f.write(body)
    return body


@pytest.mark.parametrize("nframes", [1, 2, 3, 405, 3676])
def test_save_aligns_frames_and_keeps_flags(nframes):
    with tempfile.TemporaryDirectory() as tmp:
        src, dst = os.path.join(tmp, "a.rsv"), os.path.join(tmp, "b.rsv")
        original = _make_rsv(src, nframes)
        rsv_tool.RSVFile(src).save(dst)
        out = open(dst, "rb").read()
        assert out == original
        offs = struct.unpack_from(f"<{nframes}I", out, 0x20)
        assert offs[0] == (nframes * 4 + 0x2F) & ~0xF
        assert all(x % 16 == 0 for x in offs)
        assert out[0x1C] == 1


def test_load_ignores_zero_padding_after_data_size():
    with tempfile.TemporaryDirectory() as tmp:
        src, dst = os.path.join(tmp, "a.rsv"), os.path.join(tmp, "b.rsv")
        original = _make_rsv(src, 405, padding=4096)
        r = rsv_tool.RSVFile(src)
        assert len(r.frame_data[-1]) == 16
        r.save(dst)
        assert open(dst, "rb").read() == original[:-4096]
