"""Image backend: standard image -> pics00X.rsv atlas frame.

Buzz! question images are not TIM2 files; they are frames inside the
``pics001/002/003.rsv`` IPU atlases (QAK Section 0 indexes frames in
``pics001``; the rapido/pointstealer round scrolls ``pics002``). Replacing a
question image means re-encoding one frame of the relevant atlas in place,
which the validated ``rsv_tool`` encoder does (including the mandatory
``00 00 01 B0`` end-of-bitstream terminator).
"""
from __future__ import annotations

import os

from .base import MediaBackend
from .. import native
from ..exceptions import MediaConversionError


class ImageBackend(MediaBackend):
    name = "image"
    input_extensions = (".png", ".jpg", ".jpeg", ".bmp")

    def __init__(self, qscale: int = 2):
        self.qscale = qscale

    def is_available(self) -> tuple[bool, str]:
        try:
            native.load_media()
        except Exception as exc:  # noqa: BLE001
            return False, f"missing deps (numpy/scipy/Pillow): {exc}"
        from ...utils.external import has_ffmpeg
        if not has_ffmpeg():
            return False, "ffmpeg not found on PATH"
        return True, ""

    def apply_atlas(self, atlas_path: str, frames: dict[int, str]) -> None:
        """Re-encode ``{frame_index: image_path}`` into ``atlas_path`` in place."""
        mods = native.load_media()
        rsv_tool = mods["rsv_tool"]
        if not os.path.isfile(atlas_path):
            raise MediaConversionError(f"atlas not found: {atlas_path}")
        rsv = rsv_tool.RSVFile(atlas_path)
        for idx, img_path in frames.items():
            if not os.path.isfile(img_path):
                raise MediaConversionError(f"image not found: {img_path}")
            if idx < 0 or idx >= rsv.num_frames:
                raise MediaConversionError(
                    f"frame {idx} out of range 0..{rsv.num_frames - 1} "
                    f"in {os.path.basename(atlas_path)}")
            try:
                data = rsv_tool.encode_image_to_ipu(
                    img_path, rsv.width, rsv.height, self.qscale)
            except Exception as exc:  # noqa: BLE001
                raise MediaConversionError(
                    f"encoding {img_path} -> frame {idx} failed: {exc}") from exc
            rsv.frame_data[idx] = data
        rsv.save(atlas_path)
