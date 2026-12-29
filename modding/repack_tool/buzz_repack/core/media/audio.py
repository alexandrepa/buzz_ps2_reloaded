"""Audio backend: standard audio -> VGP (Sony VAG ADPCM).

Used for music-question clips (``SONGCLIP/Sound/<clip_id>.vgp``) and, once the
speech-id mapping is finalised, spoken voiceovers (``FRASPEAK``). TTS output
(a WAV) is fed through this same backend.
"""
from __future__ import annotations

import os

from .base import MediaBackend
from .. import native
from ..exceptions import MediaConversionError


def _read_wav_22050_mono(path: str):
    """Return int16 samples if ``path`` is a 22050 Hz mono 16-bit WAV, else None."""
    import wave
    try:
        with wave.open(path, "rb") as w:
            if (w.getnchannels() == 1 and w.getframerate() == 22050
                    and w.getsampwidth() == 2):
                import numpy as np
                # .tolist() -> plain Python ints; numpy scalars make the
                # pure-Python VAG search ~100x slower.
                return np.frombuffer(w.readframes(w.getnframes()), "<i2").tolist()
    except Exception:  # noqa: BLE001 - fall back to ffmpeg
        return None
    return None


class AudioBackend(MediaBackend):
    name = "audio"
    input_extensions = (".wav", ".mp3", ".ogg", ".flac", ".m4a", ".mp4")

    def __init__(self, duration: float | None = None):
        self.duration = duration

    def is_available(self) -> tuple[bool, str]:
        from ...utils.external import has_ffmpeg
        if not has_ffmpeg():
            return False, "ffmpeg not found on PATH"
        return True, ""

    def encode(self, src_audio: str, out_vgp: str,
               duration: float | None = None) -> str:
        """Convert ``src_audio`` to a VGP written at ``out_vgp``."""
        mods = native.load_media()
        a2v = mods["audio_to_vgp"]
        if not os.path.isfile(src_audio):
            raise MediaConversionError(f"audio not found: {src_audio}")
        try:
            samples = a2v.extract_pcm(
                src_audio, duration=duration or self.duration)
            blocks = a2v.pcm_to_vag_blocks(samples)
            vgp = a2v.blocks_to_vgp(blocks)
        except Exception as exc:  # noqa: BLE001
            raise MediaConversionError(
                f"VGP encode of {src_audio} failed: {exc}") from exc
        os.makedirs(os.path.dirname(out_vgp), exist_ok=True)
        with open(out_vgp, "wb") as fh:
            fh.write(vgp)
        return out_vgp

    def encode_voice(self, src_audio: str, out_vgp: str,
                     duration: float | None = None) -> str:
        """Convert audio to a FRASPEAK voiceover VGP (mono, per-sector state).

        Unlike :meth:`encode`, this writes the per-sector ADPCM-history trailers
        the game re-seeds from (see :mod:`buzz_repack.core.media.vgp`); a plain
        zero-trailer VGP plays back as garbled/sped-up audio.
        """
        from .vgp import encode_pcm_to_vgp_mono
        mods = native.load_media()
        a2v = mods["audio_to_vgp"]
        if not os.path.isfile(src_audio):
            raise MediaConversionError(f"audio not found: {src_audio}")
        dur = duration or self.duration
        try:
            # Fast path: Piper/our WAVs are already 22050 Hz mono s16 — read them
            # directly and skip an ffmpeg spawn per file (big win in bulk jobs).
            samples = None
            if dur is None and src_audio.lower().endswith(".wav"):
                samples = _read_wav_22050_mono(src_audio)
            if samples is None:
                samples = a2v.extract_pcm(src_audio, duration=dur)
            vgp = encode_pcm_to_vgp_mono(samples)
        except Exception as exc:  # noqa: BLE001
            raise MediaConversionError(
                f"voice VGP encode of {src_audio} failed: {exc}") from exc
        os.makedirs(os.path.dirname(out_vgp), exist_ok=True)
        with open(out_vgp, "wb") as fh:
            fh.write(vgp)
        return out_vgp
