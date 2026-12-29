"""Piper TTS backend (offline neural).

Piper (https://github.com/rhasspy/piper) runs fully offline and ships good
French voices. We invoke its CLI through the external-tool wrapper. A voice is a
pair of files: ``<voice>.onnx`` and ``<voice>.onnx.json``; point the tool at a
directory of voices via ``voices_dir`` or the ``PIPER_VOICES`` env var.
"""
from __future__ import annotations

import glob
import os

from .base import TTSEngine, TTSVoice
from ..exceptions import TTSEngineError


class PiperTTS(TTSEngine):
    name = "piper"

    def __init__(self, binary: str | None = None,
                 voices_dir: str | None = None,
                 default_voice: str | None = None):
        self.binary = binary
        self.voices_dir = voices_dir or os.environ.get("PIPER_VOICES", "")
        self.default_voice = default_voice

    def _resolve_binary(self) -> str:
        from ...utils.external import require_tool
        return self.binary or require_tool("piper", "PIPER")

    def is_available(self) -> tuple[bool, str]:
        from ...utils.external import find_tool
        if not (self.binary or find_tool("piper", "PIPER")):
            return False, "piper executable not found (install piper-tts or set $PIPER)"
        if self.voices_dir and not os.path.isdir(self.voices_dir):
            return False, f"voices_dir not found: {self.voices_dir}"
        if not self.list_voices():
            return False, ("no .onnx voices found "
                           "(set voices_dir / $PIPER_VOICES)")
        return True, ""

    def list_voices(self) -> list[TTSVoice]:
        if not self.voices_dir or not os.path.isdir(self.voices_dir):
            return []
        out = []
        for onnx in sorted(glob.glob(os.path.join(self.voices_dir, "*.onnx"))):
            vid = os.path.splitext(os.path.basename(onnx))[0]
            lang = vid.split("_")[0] if "_" in vid else ""
            out.append(TTSVoice(id=vid, language=lang))
        return out

    def _voice_model(self, voice: str | None) -> str:
        voice = voice or self.default_voice
        if not voice:
            voices = self.list_voices()
            if not voices:
                raise TTSEngineError("no Piper voice available")
            voice = voices[0].id
        model = os.path.join(self.voices_dir, f"{voice}.onnx")
        if not os.path.isfile(model):
            raise TTSEngineError(f"voice model not found: {model}")
        return model

    def synthesize(self, text: str, out_wav: str,
                   voice: str | None = None) -> str:
        from ...utils.external import run
        binary = self._resolve_binary()
        model = self._voice_model(voice)
        os.makedirs(os.path.dirname(os.path.abspath(out_wav)), exist_ok=True)
        # piper reads text from stdin; --output_file writes a WAV
        argv = [binary, "--model", model, "--output_file", out_wav]
        import subprocess
        try:
            proc = subprocess.run(argv, input=text, text=True,
                                  capture_output=True)
        except FileNotFoundError as exc:
            raise TTSEngineError("piper executable not found") from exc
        if proc.returncode != 0 or not os.path.isfile(out_wav):
            raise TTSEngineError(
                f"piper failed: {(proc.stderr or '')[-300:]}")
        return out_wav

    def synthesize_batch(self, items, voice=None, progress=None):
        """Render many lines in one process via ``--json-input`` (model loads
        once — ~20x faster than per-line invocation for bulk jobs)."""
        import json
        import subprocess
        if not items:
            return []
        binary = self._resolve_binary()
        model = self._voice_model(voice)
        for _, wav in items:
            os.makedirs(os.path.dirname(os.path.abspath(wav)), exist_ok=True)
        payload = "\n".join(
            json.dumps({"text": text, "output_file": os.path.abspath(wav)})
            for text, wav in items)
        argv = [binary, "--model", model, "--json-input"]
        try:
            proc = subprocess.run(argv, input=payload, text=True,
                                  capture_output=True)
        except FileNotFoundError as exc:
            raise TTSEngineError("piper executable not found") from exc
        if proc.returncode != 0:
            raise TTSEngineError(f"piper batch failed: {(proc.stderr or '')[-300:]}")
        out = [os.path.abspath(wav) for _, wav in items]
        missing = [w for w in out if not os.path.isfile(w)]
        if missing:
            raise TTSEngineError(
                f"piper produced {len(out) - len(missing)}/{len(out)} files; "
                f"first missing: {missing[0]}")
        if progress:
            progress(len(out), len(out))
        return out
