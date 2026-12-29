"""Project workspace: extract an ISO into the editable model, save/load it,
and build a new ISO.

Layout on disk::

    <workspace>/
    ├── project.json            # manifest (source ISO, hash, pack list)
    ├── rounds/<pack>.json       # editable intermediate, one per round pack
    ├── assets/
    │   ├── images/  audio/  video/  speech/  tts/
    └── _native/                 # raw validated unpack (round CSV+meta, pak_files)

The ``_native/`` tree is the byte-perfect baseline produced by the vendored
engine; the JSON layer overlays edits on top. An un-edited workspace therefore
rebuilds to an ISO that is **byte-identical** to the source (the strongest
correctness guarantee), and edits are applied as deltas.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import re
import shutil
from typing import Optional

from . import native
from .exceptions import InvalidISOError, WorkspaceError
from .model import (MediaRef, MediaType, Project, Question, RoundPack,
                    VoiceRef, SCHEMA_VERSION)

_PACK_RE = re.compile(r"^(p\d+)(s\d+)_([a-z]+)$")
_POINTSTEALER_SENTINEL = 32766   # s1[i][7] for non-pointstealer questions


def _sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest()


def _quiet():
    """Suppress the vendored engine's stdout chatter."""
    return contextlib.redirect_stdout(io.StringIO())


def _resolve_media(meta: dict, i: int, round_type: str) -> MediaRef:
    """Resolve a question's native media slot from the QAK meta.

    Standard chain (validated): S1[i].resource_index -> S2[j].s0_index ->
    S0[k] gives type (1 wave / 2 video / 3 picture), clip id (id2) and frame.
    Pointstealer scrolling answer images live in pics002 at frames 5k-3..5k
    where k = S1[i][7].
    """
    s0, s1, s2 = meta.get("s0", []), meta.get("s1", []), meta.get("s2", [])
    if i >= len(s1):
        return MediaRef()
    entry = s1[i]
    ref = MediaRef()

    # Pointstealer answer pictures are handled separately (see
    # _resolve_answer_images); this question has no single display media.
    if round_type == "pointstealer":
        return ref

    res_idx = entry[3] if len(entry) > 3 else 0xFFFF
    flag = entry[13] if len(entry) > 13 else 0
    if flag == 1 and res_idx != 0xFFFF and res_idx < len(s2):
        j = s2[res_idx][0]
        if j < len(s0):
            s0e = s0[j]
            rtype = MediaType.from_s0_type(s0e[5])
            ref.type = rtype
            if rtype == MediaType.PICTURE:
                ref.atlas = "pics001"
                ref.frame = s0e[4]
            elif rtype in (MediaType.VIDEO, MediaType.AUDIO):
                ref.clip_id = 1_000_000 + s0e[1]
    return ref


def _resolve_answer_images(meta: dict, i: int, round_type: str) -> list[MediaRef]:
    """Pointstealer: the 4 scrolling answer pictures in pics002.

    Frames 5k-3 .. 5k where k = S1[i][7]; ordered [correct, wrong1..3]
    (5k-3 is the correct answer). Empty for other round types.
    """
    if round_type != "pointstealer":
        return []
    s1 = meta.get("s1", [])
    if i >= len(s1) or len(s1[i]) <= 7:
        return []
    k = s1[i][7]
    if not k or k == _POINTSTEALER_SENTINEL:
        return []
    return [MediaRef(type=MediaType.PICTURE, atlas="pics002", frame=5 * k - 3 + j)
            for j in range(4)]


def _resolve_voice(meta: dict, i: int, recorded_ids: set[int]) -> VoiceRef:
    """Resolve a question's spoken voiceover slot.

    The voiceover id is QAK Section 3, column 0 (one row per question; some
    round types store ``len(s3)/nq`` rows per question, so we stride). The
    native file is ``FRASPEAK/Sound/6000{vo_id:06d}.vgp`` — verified by a 0.90
    correlation between question-text length and recording duration.

    NOTE (2026-10-21): the game actually reads a u32 ``col0 | col1 << 16``
    (S3 bytes 0..3). For rows with col1 != 0 the real recording is at
    ``6{(col1 << 16) | col0:09d}.vgp``, so ``recorded`` is False for them here
    even though the disc ships their voice. See docs/SCHEMA.md.
    """
    s3, s1 = meta.get("s3", []), meta.get("s1", [])
    nq = len(s1)
    if not nq or not s3 or len(s3) % nq:
        return VoiceRef()
    step = len(s3) // nq
    row = s3[i * step]
    vo_id = row[0] if row else None
    if vo_id is None:
        return VoiceRef()
    return VoiceRef(vo_id=vo_id, recorded=vo_id in recorded_ids)


class Workspace:
    """An editable project bound to a directory on disk."""

    def __init__(self, path: str):
        self.path = os.path.abspath(path)
        self.project: Optional[Project] = None
        self._packs: dict[str, RoundPack] = {}

    # --- paths ---
    @property
    def native_dir(self) -> str:
        return os.path.join(self.path, "_native")

    @property
    def rounds_dir(self) -> str:
        return os.path.join(self.path, "rounds")

    @property
    def assets_dir(self) -> str:
        return os.path.join(self.path, "assets")

    def asset_subdir(self, kind: str) -> str:
        return os.path.join(self.assets_dir, kind)

    def _project_json(self) -> str:
        return os.path.join(self.path, "project.json")

    # ------------------------------------------------------------------ create
    @classmethod
    def create_from_iso(cls, iso_path: str, workspace_path: str,
                        name: str = "", quiet: bool = True) -> "Workspace":
        """Extract ``iso_path`` into a fresh workspace at ``workspace_path``."""
        if not os.path.isfile(iso_path):
            raise InvalidISOError(f"ISO not found: {iso_path}")
        ws = cls(workspace_path)
        os.makedirs(ws.path, exist_ok=True)
        os.makedirs(ws.rounds_dir, exist_ok=True)
        for kind in ("images", "audio", "video", "speech", "tts"):
            os.makedirs(ws.asset_subdir(kind), exist_ok=True)

        ctx = _quiet() if quiet else contextlib.nullcontext()
        try:
            with ctx:
                native.iso.cmd_unpack(iso_path, ws.native_dir)
        except Exception as exc:  # noqa: BLE001 - surface as a clean error
            raise InvalidISOError(
                f"could not unpack ISO (is this a Buzz! PS2 disc?): {exc}"
            ) from exc

        with open(os.path.join(ws.native_dir, "manifest.json")) as fh:
            manifest = json.load(fh)

        sha = _sha256(iso_path)
        game_id = ws._detect_game_id()
        ws.project = Project(
            name=name or os.path.splitext(os.path.basename(iso_path))[0],
            source_iso=os.path.abspath(iso_path),
            source_sha256=sha,
            game_id=game_id,
            pak_manifest={"iso_files": manifest.get("iso_files", {})},
        )

        native_rounds = os.path.join(ws.native_dir, "rounds")
        recorded = ws._recorded_voice_ids()
        packs = sorted(os.listdir(native_rounds))
        for pack in packs:
            rp = ws._import_pack(pack, native_rounds, recorded)
            ws._packs[pack] = rp
            ws._write_pack(rp)
        ws.project.packs = packs
        ws._capture_loc_originals()
        ws.save_project()
        return ws

    def _detect_game_id(self) -> str:
        """Best-effort SCES/SLES id from the ISO9660 file ids (optional)."""
        try:
            for name in os.listdir(self.native_dir):
                m = re.match(r"(SCES|SLES|SLUS|SCUS)[_.]?(\d{3})\.?(\d{2})",
                             name.upper())
                if m:
                    return f"{m.group(1)}-{m.group(2)}{m.group(3)}"
        except OSError:
            pass
        return ""

    def fraspeak_dir(self) -> str:
        return os.path.join(self.native_dir, "pak_files", "FRASPEAK", "Sound")

    # ----------------------------------------------------- localized names
    def loc_dir(self) -> str:
        """Directory holding the FRAROUND ``default.{str,ndx,hdr,hst}`` table."""
        return os.path.join(self.native_dir, "pak_files", "FRAROUND",
                            "BOB", "SK_FRA", "Rounds", "FRA")

    def _read_loc_blocks(self) -> list[str]:
        from .codec import locstr
        with open(os.path.join(self.loc_dir(), "default.str"), "rb") as fh:
            return locstr.read_str(fh.read())

    def _capture_loc_originals(self) -> None:
        """Snapshot the pristine text of every editable name block at extract."""
        from .subjects import name_blocks
        if self.project is None:
            return
        try:
            blocks = self._read_loc_blocks()
        except (OSError, ValueError):
            return  # table absent (non-standard disc) — renaming just no-ops
        self.project.loc_originals = {
            str(b): blocks[b] for b in sorted(name_blocks()) if b < len(blocks)
        }

    def _loc_original(self, block: int) -> str:
        """Pristine text of a name block (snapshot, else current native str)."""
        if self.project and str(block) in self.project.loc_originals:
            return self.project.loc_originals[str(block)]
        try:
            blocks = self._read_loc_blocks()
            return blocks[block] if block < len(blocks) else ""
        except (OSError, ValueError):
            return ""

    def theme_name(self, subject: int) -> str:
        """Current display name of a theme (1..20), honouring any rename."""
        from .subjects import THEME_BLOCK
        blk = THEME_BLOCK.get(subject)
        if blk is None:
            return ""
        ov = self.project.loc_overrides if self.project else {}
        return ov.get(str(blk)) or self._loc_original(blk)

    def category_name(self, category: str) -> str:
        """Current display name of a category, honouring any rename.

        ``category`` is the canonical channel name (a key of ``CATEGORY_BLOCK``).
        Returns the plain name (from the short label block, no "CHAÎNE" prefix).
        """
        from .subjects import CATEGORY_BLOCK_SHORT
        blk = CATEGORY_BLOCK_SHORT.get(category)
        if blk is None:
            return category
        ov = self.project.loc_overrides if self.project else {}
        return ov.get(str(blk)) or self._loc_original(blk) or category

    def set_theme_name(self, subject: int, name: str) -> None:
        """Rename theme ``subject`` (1..20). Empty name reverts to original."""
        from .subjects import THEME_BLOCK
        blk = THEME_BLOCK.get(subject)
        if blk is None:
            raise WorkspaceError(f"unknown subject number: {subject}")
        self._set_name_block(blk, name)
        new = self.theme_name(subject)
        for rp in self._packs.values():
            from .subjects import subject_number
            if subject_number(rp.pack_name) == subject:
                rp.subject_name = new

    def set_category_name(self, category: str, name: str) -> None:
        """Rename a category (channel). ``category`` is the canonical name.

        Writes both strings the game shows: the channel-select wheel label
        ("CHAÎNE <name>") and the short "<name>" label. Empty name reverts both.
        """
        from .subjects import (CATEGORY_BLOCK, CATEGORY_BLOCK_SHORT,
                               CHANNEL_ORDER, category_of_subject, subject_number)
        if category not in CATEGORY_BLOCK:
            raise WorkspaceError(
                f"unknown category '{category}'; one of {CHANNEL_ORDER}")
        name = name.strip()
        self._set_name_block(CATEGORY_BLOCK_SHORT[category], name)
        self._set_name_block(CATEGORY_BLOCK[category],
                             f"CHAÎNE {name}" if name else "")
        new = self.category_name(category)
        for rp in self._packs.values():
            n = subject_number(rp.pack_name)
            if n and category_of_subject(n) == category:
                rp.chain = new

    def _set_name_block(self, block: int, name: str) -> None:
        if self.project is None:
            raise WorkspaceError("no project loaded")
        if not self.project.loc_originals:   # legacy workspace: capture now
            self._capture_loc_originals()
        key = str(block)
        name = name.strip()
        if name and name != self.project.loc_originals.get(key):
            self.project.loc_overrides[key] = name
        else:
            self.project.loc_overrides.pop(key, None)

    def _recorded_voice_ids(self) -> set[int]:
        """vo_ids that have a recorded FRASPEAK file (6000NNNNNN.vgp)."""
        out: set[int] = set()
        d = self.fraspeak_dir()
        if not os.path.isdir(d):
            return out
        for fn in os.listdir(d):
            if fn.startswith("6000") and fn.endswith(".vgp"):
                try:
                    out.add(int(fn[4:-4]))
                except ValueError:
                    pass
        return out

    def _import_pack(self, pack: str, native_rounds: str,
                     recorded: set[int]) -> RoundPack:
        d = os.path.join(native_rounds, pack)
        rows = native.iso.read_csv_file(os.path.join(d, "questions.csv"))
        with open(os.path.join(d, "meta.json")) as fh:
            meta = json.load(fh)
        columns = rows[0]
        bpq = meta["bpq"]
        m = _PACK_RE.match(pack)
        subject = m.group(2) if m else ""
        round_type = m.group(3) if m else pack.split("_")[-1]

        questions: list[Question] = []
        for i, row in enumerate(rows[1:]):
            values = dict(zip(columns, row))
            q = Question(
                index=i,
                db_id=int(values.get("id", "0") or 0),
                columns=columns,
                values=values,
                media=_resolve_media(meta, i, round_type),
                voice=_resolve_voice(meta, i, recorded),
                answer_images=_resolve_answer_images(meta, i, round_type),
            )
            questions.append(q)
        from .subjects import theme_and_category
        theme, category = theme_and_category(pack)
        return RoundPack(
            pack_name=pack, bpq=bpq, columns=columns, round_type=round_type,
            questions=questions, meta=meta, subject=subject,
            chain=category, subject_name=theme,
        )

    # ------------------------------------------------------------------- load
    @classmethod
    def load(cls, workspace_path: str) -> "Workspace":
        ws = cls(workspace_path)
        if not os.path.isfile(ws._project_json()):
            raise WorkspaceError(f"no project.json in {workspace_path}")
        with open(ws._project_json()) as fh:
            ws.project = Project.from_dict(json.load(fh))
        if ws.project.schema_version != SCHEMA_VERSION:
            raise WorkspaceError(
                f"workspace schema v{ws.project.schema_version} != "
                f"v{SCHEMA_VERSION} (tool too old/new)")
        for pack in ws.project.packs:
            ws._packs[pack] = ws._read_pack(pack)
        return ws

    def _pack_json(self, pack: str) -> str:
        return os.path.join(self.rounds_dir, f"{pack}.json")

    def _read_pack(self, pack: str) -> RoundPack:
        with open(self._pack_json(pack)) as fh:
            return RoundPack.from_dict(json.load(fh))

    def _write_pack(self, rp: RoundPack) -> None:
        with open(self._pack_json(rp.pack_name), "w", encoding="utf-8") as fh:
            json.dump(rp.to_dict(), fh, ensure_ascii=False, indent=1)

    # ------------------------------------------------------------------- save
    def save_project(self) -> None:
        if self.project is None:
            raise WorkspaceError("no project loaded")
        with open(self._project_json(), "w", encoding="utf-8") as fh:
            json.dump(self.project.to_dict(), fh, ensure_ascii=False, indent=1)

    def save(self) -> None:
        """Persist project manifest and every pack JSON."""
        self.save_project()
        for rp in self._packs.values():
            self._write_pack(rp)

    # --------------------------------------------------------------- accessors
    @property
    def packs(self) -> list[str]:
        return list(self._packs.keys())

    def get_pack(self, pack: str) -> RoundPack:
        if pack not in self._packs:
            raise WorkspaceError(f"unknown pack: {pack}")
        return self._packs[pack]

    def iter_packs(self):
        return iter(self._packs.values())

    # ------------------------------------------------------------------- build
    def _reconcile_voiced_flags(self, progress=None) -> int:
        """Mark questions as voiced (QAK S3 flag) when we're adding a new
        voiceover for them, so the game actually plays the added file. Must run
        before the native meta.json is written. Returns the count flipped.
        """
        n = 0
        for rp in self._packs.values():
            for q in rp.questions:
                if q.voice.is_replaced and not q.voice.recorded:
                    if rp.mark_voiced(q.index, True):
                        n += 1
        if n and progress:
            progress(f"voiced-flag: marked {n} added voiceover(s) as voiced")
        return n

    def _apply_pack_text(self) -> None:
        """Write each pack's current text + QAK meta back to the native tree.

        Both ``questions.csv`` (text) and ``meta.json`` (QAK structure) are
        re-emitted so edits to either — including QAK section tweaks like the
        S3 "voiced" flag — reach the repack.
        """
        native_rounds = os.path.join(self.native_dir, "rounds")
        for rp in self._packs.values():
            rows = [rp.columns]
            for q in rp.questions:
                rows.append([q.values.get(c, "") for c in rp.columns])
            pack_dir = os.path.join(native_rounds, rp.pack_name)
            native.iso.write_csv(os.path.join(pack_dir, "questions.csv"), rows)
            with open(os.path.join(pack_dir, "meta.json"), "w") as fh:
                json.dump(rp.meta, fh, indent=1)

    def build(self, out_iso: str, apply_media: bool = True,
              quiet: bool = True, progress=None,
              add_new_voiceovers: bool = False) -> str:
        """Rebuild the ISO from the current workspace state.

        ``apply_media`` re-encodes any user-supplied media/TTS into native
        slots before repacking (see :mod:`buzz_repack.core.media`). With no
        media edits and no text edits, the output is byte-identical to source.
        """
        if self.project is None:
            raise WorkspaceError("no project loaded")
        if apply_media and add_new_voiceovers:
            self._reconcile_voiced_flags(progress)
        self._apply_pack_text()
        self._apply_loc_overrides(progress=progress)
        if apply_media:
            self._apply_media(progress=progress,
                              add_new_voiceovers=add_new_voiceovers)
        template = self.project.source_iso
        if not os.path.isfile(template):
            raise WorkspaceError(
                f"source ISO (build template) not found: {template}")
        ctx = _quiet() if quiet else contextlib.nullcontext()
        with ctx:
            native.iso.cmd_repack(self.native_dir, template, out_iso)
        return out_iso

    def _apply_media(self, progress=None, add_new_voiceovers: bool = False) -> None:
        """Encode pending media replacements into the native PAK files.

        Implemented by the media backends in Phase 2. Replacements are detected
        via :pyattr:`MediaRef.is_replaced`; until the backend lands, requesting
        one raises so we never silently ship an un-applied edit.
        """
        from .media import apply_replacements   # local import: optional deps
        apply_replacements(self, progress=progress,
                           add_new_voiceovers=add_new_voiceovers)

    def _apply_loc_overrides(self, progress=None) -> None:
        """Write renamed category/theme names into the FRAROUND name table.

        Rebuilds ``default.str`` and its Huffman pair ``default.hdr`` /
        ``default.hst`` from the current names (override, else pristine
        original), leaving ``default.ndx`` and every other block untouched. A
        no-op when nothing was renamed, so byte-identical rebuilds are
        preserved.
        """
        ov = self.project.loc_overrides if self.project else {}
        if not ov:
            return
        from .codec import locstr
        d = self.loc_dir()
        strp = os.path.join(d, "default.str")
        if not os.path.isfile(strp):
            raise WorkspaceError(
                "cannot rename: FRAROUND name table (default.str) not found")
        blocks = self._read_loc_blocks()
        # Reset every editable name block to its pristine original, then apply
        # overrides on top — idempotent regardless of prior build state.
        for key, original in (self.project.loc_originals or {}).items():
            b = int(key)
            if b < len(blocks):
                blocks[b] = original
        for key, name in ov.items():
            b = int(key)
            if b < len(blocks):
                blocks[b] = name
        hdr, hst = locstr.build_hdr_hst(blocks)
        with open(strp, "wb") as fh:
            fh.write(locstr.write_str(blocks))
        with open(os.path.join(d, "default.hdr"), "wb") as fh:
            fh.write(hdr)
        with open(os.path.join(d, "default.hst"), "wb") as fh:
            fh.write(hst)
        if progress:
            progress(f"names: applied {len(ov)} category/theme rename(s)")

    def ensure_pak_entry(self, pak: str, name: str) -> bool:
        """Register ``name`` in ``pak``'s native manifest if absent.

        Used when adding a brand-new file (e.g. a voiceover for a question that
        had none). Returns True if a new entry was added. The entry clones an
        existing one's zip metadata; ``pad_before`` is left non-zero so the
        repack re-aligns its data to 2048 like the rest of FRASPEAK.
        """
        mpath = os.path.join(self.native_dir, "manifest.json")
        with open(mpath) as fh:
            manifest = json.load(fh)
        entries = manifest["paks"][pak]["entries"]
        if any(e["name"] == name for e in entries):
            return False
        template = next(e for e in entries if not e["is_dir"])
        new = dict(template)
        new["name"] = name
        new["is_dir"] = False
        new["pad_before"] = template.get("pad_before") or 2048
        entries.append(new)
        with open(mpath, "w") as fh:
            json.dump(manifest, fh, indent=1)
        return True

    def verify_roundtrip(self, out_iso: str) -> bool:
        """True if ``out_iso`` is byte-identical to the source ISO."""
        if self.project is None:
            raise WorkspaceError("no project loaded")
        return _sha256(out_iso) == self.project.source_sha256
