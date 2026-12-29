"""Media backends and the replacement orchestrator.

:func:`apply_replacements` scans every question for a substituted asset or TTS
request and re-encodes it into the matching native slot inside
``_native/pak_files``. With no replacements it is a no-op, so an un-edited build
stays byte-identical to the source ISO.
"""
from __future__ import annotations

import os
from typing import Callable, Optional

from ..exceptions import MediaConversionError
from ..model import MediaType
from .audio import AudioBackend
from .images import ImageBackend
from .video import VideoBackend

__all__ = ["AudioBackend", "ImageBackend", "VideoBackend", "apply_replacements"]

Progress = Optional[Callable[[str], None]]


def _vidfra(ws) -> str:
    return os.path.join(ws.native_dir, "pak_files", "VIDFRA", "Videos")


def _songclip(ws) -> str:
    return os.path.join(ws.native_dir, "pak_files", "SONGCLIP", "Sound")


def _abs_asset(ws, source: str) -> str:
    return source if os.path.isabs(source) else os.path.join(ws.path, source)


def _pad_to_original(path: str, orig_size: int, log) -> None:
    """Zero-pad a re-encoded VIDFRA file back to its original byte size.

    VIDFRA clips/atlases are streamed by position: shrinking one shifts every
    later entry in the PAK and freezes their playback (black screen / hang),
    even in unmodified themes. The RSV parser reads frame count from the header
    and ignores trailing bytes, so padding to the original size keeps the clip
    playable while preserving the PAK layout (offsets) byte-for-byte.
    """
    if not orig_size:
        return
    cur = os.path.getsize(path)
    if cur < orig_size:
        with open(path, "ab") as fh:
            fh.write(b"\x00" * (orig_size - cur))
    elif cur > orig_size and log:
        log(f"WARNING: {os.path.basename(path)} grew "
            f"({cur} > {orig_size}); PAK layout will shift — playback may break")


def apply_replacements(ws, progress: Progress = None, tts_engine=None,
                       add_new_voiceovers: bool = False) -> dict[str, int]:
    """Apply all pending media + voiceover edits. Returns counts per kind.

    ``add_new_voiceovers=False`` (default) only replaces voiceovers that the
    game already ships, so the FRASPEAK PAK never grows and is not relocated to
    the end of the ISO — relocation of a streamed PAK breaks playback in this
    game. Set True to also add files for originally text-only questions
    (experimental; grows/relocates the PAK)."""
    def log(msg: str) -> None:
        if progress:
            progress(msg)

    # Collect edits, de-duplicating shared slots (many questions share a frame).
    atlas_frames: dict[str, dict[int, str]] = {}
    video_clips: dict[int, str] = {}
    audio_clips: dict[int, str] = {}
    voice_jobs: list = []  # (question, pack)

    for rp in ws.iter_packs():
        for q in rp.questions:
            if q.voice.is_replaced:
                voice_jobs.append((q, rp))
            # Pointstealer scrolling answer pictures (pics002 frames).
            for ai in q.answer_images:
                if ai.is_replaced and ai.atlas and ai.frame is not None:
                    atlas_frames.setdefault(ai.atlas, {})[ai.frame] = \
                        _abs_asset(ws, ai.source)
            m = q.media
            if not m.is_replaced:
                continue
            src = _abs_asset(ws, m.source)
            if m.type == MediaType.PICTURE and m.atlas and m.frame is not None:
                atlas_frames.setdefault(m.atlas, {})[m.frame] = src
            elif m.type == MediaType.VIDEO and m.clip_id:
                video_clips[m.clip_id] = src
            elif m.type == MediaType.AUDIO and m.clip_id:
                audio_clips[m.clip_id] = src
            else:
                raise MediaConversionError(
                    f"question {rp.pack_name}#{q.index}: cannot map media "
                    f"replacement (type={m.type}, atlas={m.atlas}, "
                    f"clip_id={m.clip_id})")

    counts = {"picture": 0, "video": 0, "audio": 0, "voice": 0, "skipped": 0}

    if voice_jobs:
        counts["voice"], counts["skipped"] = _apply_voiceovers(
            ws, voice_jobs, tts_engine, log, add_new_voiceovers)

    if atlas_frames:
        ib = ImageBackend()
        ib.check()
        for atlas, frames in atlas_frames.items():
            path = os.path.join(_vidfra(ws), f"{atlas}.rsv")
            log(f"image: {len(frames)} frame(s) -> {atlas}.rsv")
            orig = os.path.getsize(path) if os.path.isfile(path) else 0
            ib.apply_atlas(path, frames)
            _pad_to_original(path, orig, log)
            counts["picture"] += len(frames)

    if video_clips:
        vb = VideoBackend()
        vb.check()
        for clip_id, src in video_clips.items():
            out = os.path.join(_vidfra(ws), f"{clip_id}.rsv")
            log(f"video: {os.path.basename(src)} -> {clip_id}.rsv")
            orig = os.path.getsize(out) if os.path.isfile(out) else 0
            vb.encode(src, out)
            _pad_to_original(out, orig, log)
            counts["video"] += 1

    if audio_clips:
        ab = AudioBackend()
        ab.check()
        for clip_id, src in audio_clips.items():
            out = os.path.join(_songclip(ws), f"{clip_id}.vgp")
            log(f"audio: {os.path.basename(src)} -> {clip_id}.vgp")
            ab.encode(src, out)
            counts["audio"] += 1

    return counts


def _apply_voiceovers(ws, jobs, tts_engine, log, add_new) -> tuple[int, int]:
    """Encode question voiceovers (TTS or audio asset) into FRASPEAK slots.

    Target: ``FRASPEAK/Sound/6000{vo_id:06d}.vgp``. For questions that had no
    recording, the file is created and registered in the PAK (experimental —
    the game may not request a voiceover it never shipped).
    """
    ab = AudioBackend()
    ab.check()

    # First pass: resolve each unique vo_id to a source WAV. TTS lines are
    # collected and synthesised in one batched call (model loads once).
    seen: set[int] = set()
    skipped = 0
    encode_jobs: list[tuple[object, str]] = []   # (voice_ref, src_wav/audio)
    tts_batch: list[tuple[str, str]] = []        # (text, wav_path)
    tts_voice = None
    for q, rp in jobs:
        v = q.voice
        if v.vo_id is None:
            raise MediaConversionError(
                f"{rp.pack_name}#{q.index}: question has no voiceover slot "
                "(vo_id unknown) — cannot add a voiceover.")
        if v.vo_id in seen:
            continue
        seen.add(v.vo_id)
        if not v.recorded and not add_new:
            skipped += 1
            continue
        if v.tts.enabled:
            text = v.tts.prompt or q.text
            wav = os.path.join(ws.asset_subdir("tts"), f"{v.filename}.wav")
            tts_batch.append((text, wav))
            tts_voice = tts_voice or (v.tts.voice or None)
            encode_jobs.append((v, wav))
        else:
            encode_jobs.append((v, _abs_asset(ws, v.source)))

    if skipped:
        log(f"voice: skipped {skipped} text-only question(s) "
            "(no original recording; pass add_new_voiceovers=True to add them)")
    if tts_batch:
        from ..tts import get_default_engine
        engine = tts_engine or get_default_engine()
        engine.check()
        log(f"tts: synthesising {len(tts_batch)} voiceover(s) with "
            f"{engine.name}…")
        engine.synthesize_batch(
            tts_batch, voice=tts_voice,
            progress=lambda d, t: log(f"tts: {d}/{t} synthesised")
            if d == t or d % 250 == 0 else None)

    # Second pass: encode every resolved WAV/audio into its FRASPEAK slot.
    for i, (v, src) in enumerate(encode_jobs):
        out = os.path.join(ws.fraspeak_dir(), v.filename)
        ws.ensure_pak_entry("FRASPEAK", f"Sound/{v.filename}")
        ab.encode_voice(src, out)
        if (i + 1) % 250 == 0 or i + 1 == len(encode_jobs):
            log(f"voice: encoded {i + 1}/{len(encode_jobs)} -> VGP")
    return len(encode_jobs), skipped
