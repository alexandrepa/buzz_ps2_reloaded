"""Loader/facade for the vendored native engine.

The vendored modules in :mod:`buzz_repack.core._native` import each other by
bare module name. Rather than rewrite that validated code, we add their
directory to ``sys.path`` once and re-export the modules from here so the rest
of the Core can ``from buzz_repack.core import native`` and use
``native.iso``, ``native.codec``, etc.
"""
from __future__ import annotations

import os
import sys

_NATIVE_DIR = os.path.join(os.path.dirname(__file__), "_native")
if _NATIVE_DIR not in sys.path:
    sys.path.insert(0, _NATIVE_DIR)

# Imported for side-effect of making them available; names are re-exported with
# friendly aliases below. Heavy optional deps (numpy/scipy/PIL) are only needed
# for media work, so those imports are deferred to the media backends.
import buzz_iso_tool as iso          # noqa: E402  ISO walk + PAK + round<->csv
import buzz_round_codec as codec     # noqa: E402  HDR/HST/QAK/STR/ADT codecs

__all__ = ["iso", "codec", "load_media", "load_mapper"]


def load_media():
    """Lazily import the media-conversion modules (require numpy/scipy/PIL)."""
    import rsv_extract          # noqa: F401
    import rsv_tool             # noqa: F401
    import video_to_rsv         # noqa: F401
    import rsv_to_mp4           # noqa: F401
    import audio_to_vgp         # noqa: F401
    return {
        "rsv_extract": sys.modules["rsv_extract"],
        "rsv_tool": sys.modules["rsv_tool"],
        "video_to_rsv": sys.modules["video_to_rsv"],
        "rsv_to_mp4": sys.modules["rsv_to_mp4"],
        "audio_to_vgp": sys.modules["audio_to_vgp"],
    }


def load_mapper():
    """Lazily import the question->media mapper."""
    import qak_frame_mapper      # noqa: F401
    return sys.modules["qak_frame_mapper"]
