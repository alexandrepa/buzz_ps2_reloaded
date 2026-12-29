"""Text-to-speech engines (pluggable). Default backend: Piper (offline)."""
from __future__ import annotations

from .base import TTSEngine, TTSVoice
from .piper import PiperTTS

__all__ = ["TTSEngine", "TTSVoice", "PiperTTS", "get_default_engine"]


def get_default_engine(**kwargs) -> TTSEngine:
    """Return the default TTS engine (Piper)."""
    return PiperTTS(**kwargs)
