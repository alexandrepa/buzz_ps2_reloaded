# Intermediate workspace schema

This document describes the editable representation produced by
`buzz-repack extract` and consumed by `buzz-repack build` and the GUI.

## Why JSON (and not SQLite / YAML)

| Option | Verdict |
|--------|---------|
| **JSON (chosen)** | Human-readable, diff-/PR-friendly (modding is a sharing workflow), maps 1:1 onto the game's ~180 round packs, lets the GUI lazy-load one pack at a time instead of holding all 18,299 questions in memory, and is trivially serialisable from the dataclasses. |
| SQLite | Not diff-friendly, opaque to hand-editing, overkill for ~180 files; would hide changes from version control. |
| YAML | Same diffability as JSON but slower, whitespace-fragile, and needs a third-party parser. JSON is in the stdlib. |

## On-disk layout

```
<workspace>/
├── project.json            # manifest
├── rounds/
│   └── <pack>.json         # one editable file per round pack
├── assets/
│   ├── images/             # replacement PNG/JPG
│   ├── audio/              # replacement MP3/WAV
│   ├── video/              # replacement MP4/...
│   ├── speech/             # replacement spoken voiceover audio
│   └── tts/                # TTS-generated WAVs (intermediate)
└── _native/                # raw byte-perfect unpack (internal cache)
```

The `_native/` tree is the validated baseline (round CSV+meta and the raw
`pak_files`). The JSON layer overlays edits on top, so an un-edited build
reproduces the **byte-identical** source ISO; edits are applied as deltas.

## `project.json`

```json
{
  "name": "MyMod",
  "source_iso": "/abs/path/Buzz.iso",
  "source_sha256": "a79bf2...",
  "game_id": "SCES-55386",
  "schema_version": 1,
  "packs": ["p0001s1_stoptheclock", "..."],
  "pak_manifest": { "iso_files": { "VIDFRA": { "lba": 1185357, "size": 743843590 } } }
}
```

## `rounds/<pack>.json`

```json
{
  "schema_version": 1,
  "pack_name": "p0001s10_pointbuilder",
  "bpq": 6,
  "round_type": "pointbuilder",
  "columns": ["id","resource","question","intro","correct","wrong1","wrong2","wrong3"],
  "display": { "chain": "", "subject": "s10", "subject_name": "" },
  "questions": [
    {
      "index": 0,
      "db_id": 3099,
      "values": { "id": "3099", "resource": "...", "question": "...", "...": "..." },
      "media": {
        "type": "picture",
        "source": "original",
        "atlas": "pics001", "frame": 128,
        "clip_id": null, "speech_id": 5247,
        "tts": { "enabled": false, "prompt": "", "voice": "" }
      }
    }
  ],
  "meta": { "...verbatim QAK structure for lossless rebuild..." }
}
```

### Round-trip fidelity

* `values` mirrors the pack's CSV columns **exactly** — it is the lossless
  source of truth. Editing `values["question"]` (or via `Question.text`) is all
  that flows into the rebuilt archives.
* `meta` is the opaque QAK structure carried verbatim; the validated engine
  turns `(rows, meta)` back into byte-identical `.qak/.hst/.hdr/.str/.adt`.
* `columns` depends on the round type (`bpq` = blocks per question):
  * **6** (`stoptheclock`, `pointbuilder`, …): `id, resource, question, intro, correct, wrong1..3`
  * **5** (`allthatapply`): `id, resource, question, answer1..4`
  * **2** (`pointstealer`): `id, resource, question, intro, adt_right, adt_wrong1..3` (the `adt_*` are numeric answer-text references)

### Category & theme (`display`)

`chain` (category) and `subject_name` (theme) come from the pack's subject
number `s<N>` (1..20) via :mod:`buzz_repack.core.subjects`, reverse-engineered
from the game: subject→channel/order from `SCRIPTS.PAK/RoundSetup.clu` +
`ChannelData.clu` (5 channels: Musique, Ciné & Télé, Culture, Sport, Mode de
Vie), French names verified verbatim in the FRAROUND string table. The GUI
groups Category → Theme → Round → Questions; the CLI `list` shows them.

## Media resolution (`media` block)

`type` is the real media type from QAK Section 0 (`1=audio`, `2=video`,
`3=picture`). The slot fields tell the build where to encode a replacement:

* **picture** — `atlas` (`pics001/002/003`) + `frame`. Standard questions
  resolve through `S1.resource_index → S2.s0_index → S0.frame_index` in
  `pics001`. Pointstealer (rapido/buzzer) scrolling answers live in `pics002`
  at frames `5k-3 .. 5k` where `k = S1[i][7]` (the first frame, `5k-3`, is the
  correct answer).
* **video** / **audio** — `clip_id` = `1_000_000 + S0.id2`
  (`VIDFRA/Videos/<clip_id>.rsv` / `SONGCLIP/Sound/<clip_id>.vgp`).

### Pointstealer answer images (`answer_images`)

Pointstealer questions have no text answers — the four answers are scrolling
pictures in `pics002`. The question's `answer_images` is a list of 4
:class:`MediaRef` (PICTURE/pics002), frames `5k-3 .. 5k` where `k = S1[i][7]`,
ordered **[correct, wrong1, wrong2, wrong3]** (`5k-3` is the correct answer).
The CSV `adt_*` columns are numeric answer-text refs, not images, and are left
untouched. Replace a slot's `source` with an image asset; at build it is
re-encoded into that pics002 frame. (GUI shows 4 image slots; CLI:
`set-answer-image <ws> <pack> <q> <slot 0-3> <image>`.)

`source` is `"original"` to keep the shipped media, or a workspace-relative
path (e.g. `assets/images/foo.png`). At build time a non-original `source`
is re-encoded into the slot above; the QAK pointers are never touched, which
is the validated, safe modding path.

## Voiceover (`voice` block)

The host's spoken reading of a question is separate from the display media:

```json
"voice": { "vo_id": 10233, "recorded": true, "source": "original",
           "tts": { "enabled": false, "prompt": "", "voice": "" } }
```

* `vo_id` is QAK **Section 3, column 0** (one row per question; some round
  types store `len(S3)/nq` rows per question, so the importer strides). The
  native file is **`FRASPEAK/Sound/6000{vo_id:06d}.vgp`**. This mapping was
  confirmed by a **0.90 Pearson correlation** between question-text length and
  recording duration (shuffled control ≈ 0).
* `recorded` — whether the French build ships that file (~80% do; the rest are
  text-only on screen).
* `source` — `"original"`, a workspace-relative audio asset, or — when
  `tts.enabled` — synthesised from `tts.prompt` (default: the question text)
  with the chosen Piper `voice`. At build, the audio is encoded to a 22050 Hz
  mono VGP **with the correct per-sector trailer** (ADPCM state + `16 01`
  marker — a zero trailer plays as garbled/sped-up audio) and written to the
  FRASPEAK slot.

### Voice ids and the S3 "column 1" (corrected 2026-10-21)

The game reads QAK Section 3 bytes 0..3 as **one u32 voice id** (`col0 | col1 << 16`,
verified in the ELF: `Question_SetSpeechFromS3Type1` 0x1C0D80 → `sprintf("6%09d")`).
Column 1 is therefore **not** a "voiced" flag: the ~20% of questions with
`col1 = 1` or `2` *are* recorded, at `Sound/6{65536 + col0:09d}.vgp` or
`Sound/6{131072 + col0:09d}.vgp` (499 such files on the disc; e.g.
`6000122099.vgp` was transcribed and reads question 494 of `p0001s1_stoptheclock`).

What the current code does: `_resolve_voice` uses `6000{col0:06d}` only, so these
questions are reported as *not recorded*. With `add_new_voiceovers=True` (CLI
`--add-new-voiceovers`) the build writes the new audio at `6000{col0:06d}` and sets
column 1 to `0` (`RoundPack.mark_voiced`), which makes the game load that file —
this works (no id collision exists in the original data) and is confirmed in-game.
Caveat: if the text of such a question is edited **without** supplying a new
voiceover, the game keeps playing the original recording of the old question.
See [question-pipeline.md](../../modkit/docs/engine/question-pipeline.md).
