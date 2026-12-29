"""Exception hierarchy for the Buzz! repack tool Core.

All errors raised by the Core derive from :class:`BuzzError` so the CLI and GUI
can catch one base type and present a clean message to the user.
"""
from __future__ import annotations


class BuzzError(Exception):
    """Base class for all Core errors."""


class InvalidISOError(BuzzError):
    """The supplied file is not a recognisable Buzz! PS2 ISO."""


class WorkspaceError(BuzzError):
    """The project workspace is missing, corrupt, or has an incompatible schema."""


class CodecError(BuzzError):
    """A game archive (PAK/QAK/HST/...) could not be parsed or rebuilt."""


class MediaConversionError(BuzzError):
    """A media asset could not be converted to/from a native PS2 format."""


class TTSEngineError(BuzzError):
    """The text-to-speech backend failed or is unavailable."""


class ExternalToolError(BuzzError):
    """A wrapped external tool (ffmpeg, piper, ...) is missing or failed."""

    def __init__(self, tool: str, message: str = "", returncode: int | None = None):
        self.tool = tool
        self.returncode = returncode
        detail = f"{tool}: {message}" if message else f"{tool} failed"
        if returncode is not None:
            detail += f" (exit {returncode})"
        super().__init__(detail)
