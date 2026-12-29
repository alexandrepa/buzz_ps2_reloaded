"""Video backend: standard video -> game-format RSV clip.

Buzz! video questions are NOT PSS streams. Each clip is an ``.rsv`` with, per
frame: a 24 kHz stereo SPU-ADPCM audio chunk followed by a pics001-style IPU
video bitstream ending in the mandatory ``00 00 01 B0`` terminator. This wraps
the validated ``video_to_rsv`` primitives (the orchestration mirrors that
module's ``main`` exactly, calling its proven encoders).
"""
from __future__ import annotations

import os
import struct

from .base import MediaBackend
from .. import native
from ..exceptions import MediaConversionError


class VideoBackend(MediaBackend):
    name = "video"
    input_extensions = (".mp4", ".avi", ".mkv", ".mov", ".webm")

    def __init__(self, width: int = 320, height: int = 240, fps: int = 25,
                 qscale: int = 6, sample_rate: int = 24000):
        self.width, self.height = width, height
        self.fps, self.qscale, self.sample_rate = fps, qscale, sample_rate

    def is_available(self) -> tuple[bool, str]:
        from ...utils.external import has_ffmpeg
        if not has_ffmpeg():
            return False, "ffmpeg not found on PATH"
        try:
            native.load_media()
        except Exception as exc:  # noqa: BLE001
            return False, f"missing deps (numpy/scipy/Pillow): {exc}"
        return True, ""

    def encode(self, src_video: str, out_rsv: str,
               duration: float | None = None) -> str:
        import numpy as np
        mods = native.load_media()
        v = mods["video_to_rsv"]
        if not os.path.isfile(src_video):
            raise MediaConversionError(f"video not found: {src_video}")
        if self.width % 16 or self.height % 16:
            raise MediaConversionError("width/height must be multiples of 16")
        if self.sample_rate % self.fps:
            raise MediaConversionError("sample rate must be a multiple of fps")
        count = self.sample_rate // self.fps
        nblk = (count + 27) // 28
        try:
            frames = v.extract_video_yuv(
                src_video, self.width, self.height, self.fps, duration)
            if not frames:
                raise MediaConversionError("no video frames decoded")
            L, R = v.extract_audio_pcm(src_video, self.sample_rate, duration)
            if L is None:
                L = np.zeros(len(frames) * count, np.int64)
                R = L
            need = len(frames) * count + nblk * 28
            if len(L) < need:
                L = np.concatenate([L, np.zeros(need - len(L), np.int64)])
                R = np.concatenate([R, np.zeros(need - len(R), np.int64)])

            frames_data = []
            sL, sR = (0, 0), (0, 0)
            for i, (Y, Cb, Cr) in enumerate(frames):
                bL, sL, hL = v.encode_channel_frame(L, i * count, count, nblk, *sL)
                bR, sR, hR = v.encode_channel_frame(R, i * count, count, nblk, *sR)
                sec = bytearray()
                sec += struct.pack("<H", count)
                sec += struct.pack("<4h", hL[0], hL[1], hR[0], hR[1])
                for x, y in zip(bL, bR):
                    sec += x
                    sec += y
                while len(sec) % 16:
                    sec.append(0x00)
                sec += v.encode_frame_video(
                    Y, Cb, Cr, self.width, self.height, self.qscale)
                frames_data.append(bytes(sec))
            rsv = v.build_rsv(frames_data, self.width, self.height,
                              self.fps, self.sample_rate)
        except MediaConversionError:
            raise
        except Exception as exc:  # noqa: BLE001
            raise MediaConversionError(
                f"RSV encode of {src_video} failed: {exc}") from exc
        os.makedirs(os.path.dirname(out_rsv), exist_ok=True)
        with open(out_rsv, "wb") as fh:
            fh.write(rsv)
        return out_rsv
