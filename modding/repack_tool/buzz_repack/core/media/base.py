"""Abstract media backend interface.

Each backend converts a standard user asset (PNG/JPG, MP3/WAV, MP4/AVI) into a
native PS2 slot inside the unpacked ``_native/pak_files`` tree. Backends depend
on numpy/scipy/Pillow/ffmpeg and on the vendored encoders, so they are imported
lazily by the orchestrator.
"""
from __future__ import annotations

import abc


class MediaBackend(abc.ABC):
    """Common interface for media converters."""

    #: human-readable name for logs/errors
    name: str = "media"

    #: file extensions this backend accepts as input (lowercase, with dot)
    input_extensions: tuple[str, ...] = ()

    @abc.abstractmethod
    def is_available(self) -> tuple[bool, str]:
        """Return ``(ok, reason)``; ``reason`` explains any missing dependency."""

    def check(self) -> None:
        ok, reason = self.is_available()
        if not ok:
            from ..exceptions import MediaConversionError
            raise MediaConversionError(f"{self.name} unavailable: {reason}")
