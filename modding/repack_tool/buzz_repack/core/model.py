"""Intermediate data model for the Buzz! repack workspace.

Design (see ``docs/SCHEMA.md`` for the full rationale):

* **JSON, one file per round pack** under ``rounds/``, plus a top-level
  ``project.json`` manifest. JSON was chosen over SQLite/YAML because it is
  human-readable, diff-/PR-friendly (this is an open-source modding workflow),
  maps 1:1 onto the game's ~180 packs, and lets the GUI lazy-load per pack
  instead of holding all 18,299 questions in one document.
* **Round-trip is guaranteed** by carrying the opaque QAK ``meta`` verbatim and
  the exact column values for every question; the validated native engine turns
  ``(rows, meta)`` back into byte-identical archive files.
* **Media is referenced, never embedded.** A :class:`MediaRef` names the native
  slot a question already uses (atlas+frame / clip id / speech id) and, if the
  user supplied a replacement, the relative path of a standard asset (PNG/MP4/
  MP3) or a TTS request. Replacements are re-encoded into that slot at build
  time, leaving the QAK pointers untouched (the validated modding path).

The dataclasses here are plain and JSON-serialisable via :func:`to_dict` /
:func:`from_dict`; the model layer has no dependency on the GUI or CLI.
"""
from __future__ import annotations

from dataclasses import dataclass, field, asdict
from enum import Enum
from typing import Any, Optional

SCHEMA_VERSION = 1


class MediaType(str, Enum):
    """Real media type of a question (from QAK Section 0 ``resource_type``)."""

    NONE = "none"
    AUDIO = "audio"       # S0 type 1 -> SONGCLIP Sound/<id>.vgp
    VIDEO = "video"       # S0 type 2 -> VIDFRA Videos/<id>.rsv
    PICTURE = "picture"   # S0 type 3 -> VIDFRA pics00X.rsv frame N

    @classmethod
    def from_s0_type(cls, t: int) -> "MediaType":
        return {1: cls.AUDIO, 2: cls.VIDEO, 3: cls.PICTURE}.get(t, cls.NONE)


@dataclass
class TTSRef:
    """Text-to-speech request for a question's voiceover."""

    enabled: bool = False
    prompt: str = ""          # text to speak; empty -> use the question text
    voice: str = ""           # engine voice id; empty -> engine default

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)

    @classmethod
    def from_dict(cls, d: dict[str, Any] | None) -> "TTSRef":
        if not d:
            return cls()
        return cls(enabled=bool(d.get("enabled", False)),
                   prompt=d.get("prompt", ""), voice=d.get("voice", ""))


@dataclass
class MediaRef:
    """Where a question's *display* media lives natively, and any replacement.

    This is the on-screen media (picture/video/audio clip) attached to the
    question — distinct from the spoken voiceover (see :class:`VoiceRef`).
    ``source`` is ``"original"`` to keep the shipped media, or a workspace-
    relative path (e.g. ``assets/images/q19.png``) to substitute.
    """

    type: MediaType = MediaType.NONE
    source: str = "original"
    # PICTURE slot
    atlas: Optional[str] = None         # "pics001" | "pics002" | "pics003"
    frame: Optional[int] = None
    # VIDEO / AUDIO clip slot (1000xxx); AUDIO also has a SONGCLIP sound id
    clip_id: Optional[int] = None

    @property
    def is_replaced(self) -> bool:
        return self.source != "original"

    def to_dict(self) -> dict[str, Any]:
        d = asdict(self)
        d["type"] = self.type.value
        return d

    @classmethod
    def from_dict(cls, d: dict[str, Any] | None) -> "MediaRef":
        if not d:
            return cls()
        return cls(
            type=MediaType(d.get("type", "none")),
            source=d.get("source", "original"),
            atlas=d.get("atlas"),
            frame=d.get("frame"),
            clip_id=d.get("clip_id"),
        )


@dataclass
class VoiceRef:
    """The host's spoken reading of the question (FRASPEAK voiceover).

    The native file is ``FRASPEAK/Sound/6000{vo_id:06d}.vgp`` where ``vo_id``
    is the question's voiceover id (QAK Section 3, column 0). About 70% of
    questions have a recording (``recorded``); the rest are text-only in the
    French build. ``source`` is ``"original"``, a workspace-relative audio
    asset, or — when ``tts.enabled`` — synthesised from the question text.
    """

    vo_id: Optional[int] = None
    recorded: bool = False
    source: str = "original"
    tts: TTSRef = field(default_factory=TTSRef)

    @property
    def is_replaced(self) -> bool:
        return self.source != "original" or self.tts.enabled

    @property
    def filename(self) -> Optional[str]:
        return None if self.vo_id is None else f"6000{self.vo_id:06d}.vgp"

    def to_dict(self) -> dict[str, Any]:
        d = asdict(self)
        d["tts"] = self.tts.to_dict()
        return d

    @classmethod
    def from_dict(cls, d: dict[str, Any] | None) -> "VoiceRef":
        if not d:
            return cls()
        return cls(
            vo_id=d.get("vo_id"),
            recorded=bool(d.get("recorded", False)),
            source=d.get("source", "original"),
            tts=TTSRef.from_dict(d.get("tts")),
        )


@dataclass
class Question:
    """A single question.

    ``values`` mirrors the pack's CSV columns exactly (the lossless source of
    truth for archive round-trip). The typed accessors below are convenience
    views the GUI/CLI use; they read/write ``values`` so edits stay lossless.
    """

    index: int
    db_id: int
    columns: list[str]
    values: dict[str, str]
    media: MediaRef = field(default_factory=MediaRef)
    voice: VoiceRef = field(default_factory=VoiceRef)
    # Pointstealer: the 4 scrolling answer pictures (pics002), ordered
    # [correct, wrong1, wrong2, wrong3]; empty for other round types.
    answer_images: list["MediaRef"] = field(default_factory=list)

    # --- typed convenience views (backed by ``values``) ---
    @property
    def text(self) -> str:
        return self.values.get("question", "")

    @text.setter
    def text(self, v: str) -> None:
        self.values["question"] = v

    @property
    def intro(self) -> str:
        return self.values.get("intro", "")

    @intro.setter
    def intro(self, v: str) -> None:
        if "intro" in self.columns:
            self.values["intro"] = v

    @property
    def answers(self) -> list[str]:
        """Display list of answer texts (shape depends on round type)."""
        if "correct" in self.columns:
            return [self.values.get(k, "") for k in
                    ("correct", "wrong1", "wrong2", "wrong3")]
        if "answer1" in self.columns:
            return [self.values.get(f"answer{i}", "") for i in range(1, 5)]
        # pointstealer: text answer + numeric refs
        return [self.values.get(k, "") for k in
                ("adt_right", "adt_wrong1", "adt_wrong2", "adt_wrong3")]

    @property
    def is_pointstealer(self) -> bool:
        return bool(self.answer_images)

    def to_dict(self) -> dict[str, Any]:
        return {
            "index": self.index,
            "db_id": self.db_id,
            "values": self.values,
            "media": self.media.to_dict(),
            "voice": self.voice.to_dict(),
            "answer_images": [m.to_dict() for m in self.answer_images],
        }

    @classmethod
    def from_dict(cls, d: dict[str, Any], columns: list[str]) -> "Question":
        return cls(
            index=d["index"],
            db_id=d["db_id"],
            columns=columns,
            values=dict(d["values"]),
            media=MediaRef.from_dict(d.get("media")),
            voice=VoiceRef.from_dict(d.get("voice")),
            answer_images=[MediaRef.from_dict(x)
                           for x in d.get("answer_images", [])],
        )


@dataclass
class RoundPack:
    """One round pack (e.g. ``p0001s11_pointstealer``)."""

    pack_name: str
    bpq: int
    columns: list[str]
    round_type: str
    questions: list[Question]
    meta: dict[str, Any]                 # verbatim QAK meta for lossless rebuild
    chain: str = ""                      # display category (e.g. "Musique")
    subject: str = ""                    # display subject code (e.g. "s11")
    subject_name: str = ""               # display theme (e.g. "Classiques du Rock")

    def _s3_step(self) -> int:
        """S3 rows per question (1 for most round types, 2 for e.g. passthebomb)."""
        nq = len(self.questions)
        s3 = self.meta.get("s3", [])
        if nq and s3 and len(s3) % nq == 0:
            return len(s3) // nq
        return 0

    def mark_voiced(self, qindex: int, voiced: bool = True) -> bool:
        """Zero (or restore to 1) QAK S3 column 1 for a question.

        Column 1 is the high half of the u32 voice id the game reads from S3
        bytes 0..3 (``col0 | col1 << 16`` -> ``Sound/6%09d.vgp``; verified in the
        ELF, see docs/SCHEMA.md). It is not a "voiced" flag: questions shipping
        with 1 or 2 are recorded at ``6{65536|131072 + col0:09d}.vgp``. Zeroing it
        (on every S3 row of the question) makes the game load
        ``6000{col0:06d}.vgp`` instead, where our voiceover is written — confirmed
        in-game. ``voiced=False`` writes 1, which is only correct for questions
        that originally had 1. Returns True if anything changed.
        """
        step = self._s3_step()
        if not step:
            return False
        s3 = self.meta["s3"]
        val = 0 if voiced else 1
        changed = False
        for r in range(step):
            row = s3[qindex * step + r]
            if len(row) > 1 and row[1] != val:
                row[1] = val
                changed = True
        return changed

    def to_dict(self) -> dict[str, Any]:
        return {
            "schema_version": SCHEMA_VERSION,
            "pack_name": self.pack_name,
            "bpq": self.bpq,
            "columns": self.columns,
            "round_type": self.round_type,
            "display": {
                "chain": self.chain,
                "subject": self.subject,
                "subject_name": self.subject_name,
            },
            "questions": [q.to_dict() for q in self.questions],
            "meta": self.meta,
        }

    @classmethod
    def from_dict(cls, d: dict[str, Any]) -> "RoundPack":
        cols = d["columns"]
        disp = d.get("display", {})
        return cls(
            pack_name=d["pack_name"],
            bpq=d["bpq"],
            columns=cols,
            round_type=d.get("round_type", ""),
            questions=[Question.from_dict(q, cols) for q in d["questions"]],
            meta=d["meta"],
            chain=disp.get("chain", ""),
            subject=disp.get("subject", ""),
            subject_name=disp.get("subject_name", ""),
        )


@dataclass
class Project:
    """Top-level workspace manifest."""

    name: str
    source_iso: str
    source_sha256: str
    game_id: str = ""
    schema_version: int = SCHEMA_VERSION
    packs: list[str] = field(default_factory=list)   # pack names (= round file stems)
    pak_manifest: dict[str, Any] = field(default_factory=dict)  # native PAK metadata
    # Renamed category/theme display names, keyed by FRAROUND ``default.str``
    # block index (as a string, for JSON). Empty -> names unchanged.
    loc_overrides: dict[str, str] = field(default_factory=dict)
    # Pristine original text of every editable name block, captured at extract
    # so a rename can be undone and rebuilds stay idempotent.
    loc_originals: dict[str, str] = field(default_factory=dict)

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)

    @classmethod
    def from_dict(cls, d: dict[str, Any]) -> "Project":
        return cls(
            name=d["name"],
            source_iso=d["source_iso"],
            source_sha256=d["source_sha256"],
            game_id=d.get("game_id", ""),
            schema_version=d.get("schema_version", SCHEMA_VERSION),
            packs=list(d.get("packs", [])),
            pak_manifest=d.get("pak_manifest", {}),
            loc_overrides=dict(d.get("loc_overrides", {})),
            loc_originals=dict(d.get("loc_originals", {})),
        )
