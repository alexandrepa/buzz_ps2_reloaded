"""Core business logic for the Buzz! PS2 repack tool.

Public API — completely decoupled from any UI::

    from buzz_repack.core import Workspace
    ws = Workspace.create_from_iso("game.iso", "myproject/")
    ws.get_pack(ws.packs[0]).questions[0].text = "..."
    ws.save()
    ws.build("modded.iso")
"""
from __future__ import annotations

from .exceptions import (BuzzError, CodecError, ExternalToolError,
                         InvalidISOError, MediaConversionError, TTSEngineError,
                         WorkspaceError)
from .model import (MediaRef, MediaType, Project, Question, RoundPack, TTSRef,
                    VoiceRef, SCHEMA_VERSION)
from .workspace import Workspace

__all__ = [
    "Workspace", "Project", "RoundPack", "Question", "MediaRef", "MediaType",
    "TTSRef", "VoiceRef", "SCHEMA_VERSION",
    "BuzzError", "InvalidISOError", "WorkspaceError", "CodecError",
    "MediaConversionError", "TTSEngineError", "ExternalToolError",
]
