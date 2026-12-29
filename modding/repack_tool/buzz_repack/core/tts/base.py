"""Abstract TTS engine interface.

A TTS engine turns text into a WAV file on disk. The audio backend then
converts that WAV into the native VGP slot, so engines stay decoupled from PS2
formats and are trivially swappable (Piper today, cloud/others later).
"""
from __future__ import annotations

import abc
from dataclasses import dataclass


@dataclass
class TTSVoice:
    id: str
    language: str = ""
    description: str = ""


class TTSEngine(abc.ABC):
    name: str = "tts"

    @abc.abstractmethod
    def is_available(self) -> tuple[bool, str]:
        """Return ``(ok, reason)``."""

    @abc.abstractmethod
    def list_voices(self) -> list[TTSVoice]:
        ...

    @abc.abstractmethod
    def synthesize(self, text: str, out_wav: str,
                   voice: str | None = None) -> str:
        """Render ``text`` to ``out_wav``; return the path."""

    def synthesize_batch(self, items: list[tuple[str, str]],
                         voice: str | None = None,
                         progress=None) -> list[str]:
        """Render many ``(text, out_wav)`` pairs. Default: loop ``synthesize``.

        Engines that can keep the model resident across many lines (e.g. Piper's
        ``--json-input``) should override this for a large speedup.
        """
        out = []
        for i, (text, wav) in enumerate(items):
            out.append(self.synthesize(text, wav, voice=voice))
            if progress:
                progress(i + 1, len(items))
        return out

    def check(self) -> None:
        ok, reason = self.is_available()
        if not ok:
            from ..exceptions import TTSEngineError
            raise TTSEngineError(f"{self.name} unavailable: {reason}")
