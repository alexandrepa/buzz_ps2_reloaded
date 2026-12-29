# QAK File Format — Complete Specification

## Overview

The `.qak` file is the main question data container for **Buzz! Quiz TV** (PS2). Each QAK file contains all questions for a specific round type within a question pack. QAK files are stored inside `.PAK` archives (ZIP with store compression) alongside companion `.hdr` and `.hst` files that hold Huffman-compressed text data.

**Key principle**: The QAK file is a **section-based binary format** with exactly **11 sections** (types 0x0000–0x000A). An index table at a fixed offset provides pointers and entry counts for each section.

**Companion files** (same base name, same PAK):
- `.hdr` — Huffman dictionary (UTF-16 symbol frequencies), `.hst` — Huffman-compressed text blocks,
  `.str` — the same blocks as UTF-16 text, `.adt` — a tab-separated summary (see [text.md](text.md))
- `.qak` — binary question structure, resources, voices (this page)

**Related:** [images.md](images.md) (QAK → picture shown), [video.md](video.md), [audio.md](audio.md),
[../engine/question-pipeline.md](../engine/question-pipeline.md) (how the ELF reads all this).
Tools: `tools/buzz_round_codec.py` (parse/build every file), `tools/analysis/resize_pack.py` (rebuild a pack with any
number of questions, new text/picture/sound/video/pointstealer questions).

---

## File Header (0x000–0x173)

| Offset | Size | Type | Description |
|--------|------|------|-------------|
| 0x00 | 2 | u16 | BOM marker: `0xFFFE` (little-endian) |
| 0x02 | 2 | u16 | Version: `0x0001` |
| 0x04 | 2 | u16 | Round type: always `0x03EA` (the actual round type is determined by the filename, not this field) |
| 0x06 | 2 | u16 | Unknown field |
| 0x08 | 2 | u16 | Number of sections: always `11` (0x000B) |
| 0x0A | 2 | u16 | Unknown field |
| 0x0C | 4 | u32 | FRA offset: `0x0000017C` (offset to language index table) |
| 0x10 | 4 | u32 | Flags |
| 0x14 | 192 | str | Pack name (null-padded UTF-16LE or ASCII) |
| 0xD4 | 160 | str | Copyright notice (null-padded) |
| 0x174 | 8 | str | Language tag: `"FRA\x00"` + padding |

> The 160 bytes at 0xD4 are a 128-byte copyright and a 32-byte skin name at **0x154** (`SK_ESP` on SCES-55213,
> empty on SCES-55386). Another edition uses an older 9-section layout: see
> [the 9-section variant](#the-9-section-variant-buzz-escuela-de-talentos-sces-55213) at the end of this page.

---

## Section Index Table (0x17C)

Starting at offset `0x17C`, there are exactly 11 entries of 8 bytes each:

| Offset | Size | Type | Description |
|--------|------|------|-------------|
| +0 | 4 | u32 | Absolute offset (pointer) to section data |
| +4 | 2 | u16 | Number of entries in this section |
| +6 | 2 | u16 | Section type ID (0x0000–0x000A) |

A count of 0 with ptr of 0x0000 means the section is absent.

---

## Section Type Summary

| Type | Name | Entry Size | Description |
|------|------|-----------|-------------|
| 0 | Resources | 16 bytes | Media resource definitions (wave/video/picture) |
| 1 | Questions | 36 bytes | Main question entry table |
| 2 | VGP Resources | 4 bytes | VGP resource group assignments |
| 3 | Voice / Segue rows | 8 bytes | u32 voice id + text block + row type (see Section 3) |
| 4 | Answer Text | 4 bytes | Answer text block references |
| 5 | Difficulty | 2 bytes | Difficulty scores (always 115) |
| 6 | Language Types | 2 bytes | Per-question text block role type labels |
| 7 | Id index (secondary) | variable | Sorted id list + checkpoints (all zeros in standard packs) |
| 8 | Id index | variable | Sorted question db ids + checkpoint every 10 |
| 9 | Metadata A | ~40 bytes | Internal metadata with pointers |
| 10 | Metadata B | ~104 bytes | Section 6 type counts and mapping table |

---

## Section 0: Resources (16 bytes/entry)

Present only in rounds with flag=1 questions (pointbuilder, fastestfinger, highstakes) or category-based rounds (pointstealer). Defines the media resources (images, videos, audio clips) associated with questions.

| Offset | Size | Type | Description |
|--------|------|------|-------------|
| +0x00 | 4 | u32 | `resource_id_1` — Primary resource identifier |
| +0x04 | 4 | u32 | `resource_id_2` — Always `resource_id_1 - 1`. Used for file lookup |
| +0x08 | 2 | u16 | Reserved (always 0) |
| +0x0A | 2 | u16 | `frame_index` — Frame in pics001.rsv (type=3) or 0 (type=1,2) |
| +0x0C | 1 | u8  | `resource_type` — **1**=wave, **2**=video, **3**=picture |
| +0x0D | 1 | u8  | `sub` — Always 0x10 |
| +0x0E | 1 | u8  | `aspect` — Always 0 |
| +0x0F | 1 | u8  | `flag` — Always 0 |

### Media file lookup by resource_type

| type | Media | File formula | PAK | Count |
|------|-------|-------------|-----|-------|
| 1 | Audio clip | `Sound/{1000000 + id2}.vgp` | SONGCLIP.PAK | 66 unique |
| 2 | Video clip | `Videos/{1000000 + id2}.rsv` | VIDFRA.PAK | 109 unique |
| 3 | Static image | `pics001.rsv` frame `frame_index` | VIDFRA.PAK | 399 unique frames |

All mappings verified: 66/66 wave, 109/109 video, 399/399 picture — perfect matches.

---

## Section 1: Questions (36 bytes/entry)

The core question entry table. Each entry describes one question.
**Verified in the ELF** (`Qak_BuildQuestion` 0x1C2450, `Question_InitFromS1` 0x1C09D8,
`Qak_GetQuestionResourceLists` 0x1C3EA8 — see [../engine/question-pipeline.md](../engine/question-pipeline.md)).
The engine never reads a field by "meaning": every index below is the *start* of a run in another
section and the four count bytes at 0x1F–0x23 give the run lengths.

| Offset | Size | Type | Field | Read by the game as |
|--------|------|------|-------|---------------------|
| 0x00 | 4 | u32 | `db_id` | Question database id (= `.adt` Id, = S8 index). Runtime `+0x08`. **Not** an HST offset. |
| 0x04 | 4 | str | `lang_tag` | `"FRA\x00"`. Runtime `+0x0C`. |
| 0x08 | 2 | u16 | `vgp_speech_id` (legacy name) | Runtime `+0x10` (u32 read of 0x08..0x0B). |
| 0x0A | 2 | u16 | *(reserved)* | Always 0. |
| 0x0C | 2 | u16 | `s6_index` | First S6 entry (count = byte 0x1F). |
| 0x0E | 2 | u16 | `s2_index` | First S2 entry (count = byte 0x20). 0xFFFF when count is 0. |
| 0x10 | 2 | u16 | `s3_index` | First S3 row (count = byte 0x21). Was "question_x2" (= q*2 because there are 2 rows/question). |
| 0x12 | 2 | u16 | `s5_index` | First S5 entry (count = byte 0x22). Was "question_seq". |
| 0x14 | 2 | u16 | *(reserved)* | Runtime `+0x14`. Always 0. |
| 0x16 | 2 | u16 | `marker` | Runtime `+0x16`. Always `0x7FFE`. |
| 0x18 | 2 | u16 | `s4_index` | First S4 row (count = byte 0x23). Was the low half of "sequential_id" (= q*4). |
| 0x1A | 2 | u16 | `flags` | Runtime `+0x1C` (getter `Question_GetFlags`). `0x0008` on text-only questions, 0 otherwise. |
| 0x1C | 1 | u8 | `question_type` | Runtime `+0x18` (`GetQuestionType`, enum below). Observed: 0 in all standard rounds, 8 allthatapply, 10 pointstealer. |
| 0x1D | 1 | u8 | `resource_type` | Runtime `+0x19`. Preferred resource type (sort criterion). |
| 0x1E | 1 | u8 | `resource_subtype` | Runtime `+0x1A`. 1=general, 2=celebrity, 3=sketch. |
| 0x1F | 1 | u8 | `s6_count` | Number of S6 entries (2, 3, 6, 7…). **Was wrongly documented as "aspect_ratio".** |
| 0x20 | 1 | u8 | `resource_count` | Number of S2→S0 resources. **Was wrongly documented as a 0/1 "flag".** |
| 0x21 | 1 | u8 | `s3_count` | Number of S3 rows (2; 1 for allthatapply). |
| 0x22 | 1 | u8 | `s5_count` | Number of S5 entries (always 1). |
| 0x23 | 1 | u8 | `s4_count` | Number of S4 rows (always 4). |

### Key Fields

- **`resource_count`** (0x20): 0 = text-only question, 1 = the question has a media resource.
  All questions with a resource are listed before text-only ones.
- **`s6_index` / `s6_count`**: the S6 run of the question (pattern table in Section 6).
- **`flags`** (0x1A): together with `s4_index` this is the old "sequential_id" u32
  (`q*4` or `0x00080000 + q*4`): the `0x0008` high half marks text-only questions.
- **`resource_type/subtype`**: present for all questions; for text-only ones they are the
  "preferred resource type" (`QUORDER_QUESTIONBYPREFERREDRESOURCETYPE`).

---

## Section 2: VGP Resources (4 bytes/entry)

Present only for rounds that have flag=1 questions. Maps questions to VGP resource groups.

| Offset | Size | Type | Description |
|--------|------|------|-------------|
| +0 | 2 | u16 | VGP group index (groups questions sharing the same visual resource) |
| +2 | 2 | u16 | Always 1 |

Indexed by `Section 1[q].resource_index` (0-based, sequential for flag=1 questions).

---

## Section 3: Voice / Segue rows (8 bytes/entry)

**Verified in the ELF** (`Qak_BuildQuestion` → `Question_SetSpeechFromS3Type1` 0x1C0D80 /
`Question_SetSegueFromS3Type2` 0x1C0DA8). Each question owns `s3_count` (= 2) rows starting at
`S1.s3_index`.

| Offset | Size | Type | Description |
|--------|------|------|-------------|
| +0 | 4 | **u32** | **Voice id**. The game reads one u32: `col0 | (col1 << 16)`. |
| +4 | 2 | u16 | HST block index (1-based) of the associated text |
| +6 | 2 | u16 | Row type: **1** = question voice + intro text, **2** = segue voice + correct-answer text |

What the engine does with each row:

| Row type | Runtime field | Script getter | File loaded |
|---|---|---|---|
| 1 | `+0x24` = voice id, `+0x20` = block | `GetCurrentQuestionSpeechId` | `FRASPEAK/Sound/6%09d.vgp` |
| 2 | `+0x2C` = voice id, `+0x28` = block | `GetCurrentQuestionSequeSpeechId` / `GetCurrentQuestionSegueId` | `FRASPEAK/Sound/7%09d.vgp` (**no 7* file ships with the game**: missing files are tolerated) |

> ⚠️ **col1 is NOT a "voiced" flag** (as older tools assumed). It is the
> high half of the voice id. In the original disc every standard-round question has its file:
> `col1=0` → `6000000000+col0`, `col1=1` → `6000065536+col0`, `col1=2` → `6000131072+col0`
> (433 + 66 such files for pointbuilder alone). Only `allthatapply` rounds have no voice at all.
> **Proof:** `6000122099.vgp` (= 65536 + 56563, col1=1) transcribed with faster-whisper reads
> "Quelle chanson de Chuck Berry a été reprise par Johnnie Allan dans une version cajun ?" =
> question db 494 of `p0001s1_stoptheclock`.
> Setting col1 to 0 and shipping `60000{col0:05d}` works (no collision exists in the original data,
> verified), but the "real" recorded voice of those questions lives at the full id.

### Entries per Question by Round Type

| Round Type | S3 rows/question | Description |
|------------|-------------------|-------------|
| Standard (6 round types) | 2 | One type=1 (voice + intro block) + one type=2 (segue + correct answer block) |
| allthatapply | 1 | One type=1 only |
| pointstealer | 2 | Cross-referenced intro + next question pointer |

### Relationship with Section 6

Section 3 rows correspond **1:1** with Section 6 entries of types 7 and 8:
- Section 6 type 7 → S3 row type 1
- Section 6 type 8 → S3 row type 2

---

## Section 4: Answer Text (4 bytes/entry)

References text blocks in the HST for answer choices.

| Offset | Size | Type | Description |
|--------|------|------|-------------|
| +0 | 2 | u16 | HST block index (1-based, or last entry may be out-of-range sentinel) |
| +2 | 2 | u16 | Answer type |

### Standard Round Types (pointbuilder, stoptheclock, etc.)

4 entries per question:
- Position 0: type=5 (wrong answer 1)
- Position 1: type=1 (wrong answer 2)
- Position 2: type=1 (wrong answer 3)
- Position 3: type=1 (OVERLAP — points to next question's question text block)

**⚠️ CRITICAL**: The **correct answer** is NOT in Section 4! It's in **Section 3 type=2**. All Section 4 entries are **wrong answers**. The 4th entry (position 3) overlaps with the next question's question text block and is NOT a real answer. For the last question, this entry points to a block index beyond the total block count (sentinel).

### allthatapply Format

4 entries per question:
- Entries with type=5 and type=1 represent answer choices
- S3 entry (type=1) is the primary correct answer
- Multiple type=5 entries may exist (cross-reference answer logic)
- Last entry overlaps with next question text

### pointstealer Format

4 entries per question using types 6 and 2:
- Block indices cross-reference OTHER questions' blocks (not sequential)
- This round re-uses question blocks for the "steal" mechanic

**Verified 2026-10-22 (packs, ELF and in-game screenshots):** the round asks « LAQUELLE DE CES IMAGES … ? » and shows
**4 pictures** in turn on the studio screen. They come from **`Videos/pics002.rsv`** (`PointStealerRoundStart.clu`:
`DoStandardMultiplayerRoundSetup('pics002')`), not from the S0 frame field:
- S1 u16 at **0x16** = block number N (614, 615… one per question in the originals);
- `GetQuestionPicturesAsAnswerFrameNumber` (0x2017d8) returns `(N-1)*(count+1)+1` with count = number of answer
  pictures (`GetQuestionNumberOfAnswerPictures` 0x201770: S4/answer entries whose id < 32000; 2 → stride 3, 4 → stride 5);
- block N of pics002 = `[2x2 overview, picture 1, picture 2, picture 3, picture 4]` in S4 order (e.g. N=614 for
  « QUE RETROUVE-T-ON À LA FIN D'UN GRAND PRIX DE F1 ? »: overview, chequered flag, kite, dice, eclipse).
2 blocks per question (question, intro), S2 empty, S0 = one resource per answer `[id, id-1, 0, 0, frame, 3, 0x10, 0, 0]`
(frame unused here), S4 = 4 rows `[s0_index, 6|2]`: **6 = correct picture**, first in every original question.
The `.adt` row lists the 4 ids. Generated by `resize_pack.build_pointstealer_pack` + content_builder (new 5-frame
blocks appended to pics002, N = 736…).

---

## Section 5: Difficulty Scores (2 bytes/entry)

One u16 per question. In all observed packs, every entry is `115`.

---

## Section 6: Language Block Type Array (2 bytes/entry)

An array of u16 type IDs that describes what KIND of data each question's slots contain. Each question "owns" a contiguous range of entries starting at `Section 1[q].s6_index`.

### Type IDs and Their Semantics

| Type | Meaning | Block Offset | When Present |
|------|---------|-------------|--------------|
| 1 | Question text block | 0 | flag=0 (text-only) questions only |
| 2 | Intro/bet text block | 1 | flag=0 questions only |
| 3 | Correct answer text block | 2 | flag=0 questions only |
| 4 | Sketch resource marker | — | subtype=3 (sketch) questions only |
| 5 | Pointstealer special | — | pointstealer round only |
| 6 | Wrong answer text block | 4 | flag=0 questions only |
| 7 | Subject intro (S3 type=1) | 1 | ALL questions |
| 8 | Subject name/answer (S3 type=2) | 2 | ALL questions |

### Per-Question Type Patterns

| Question Type | Section 6 Types | Count |
|---------------|----------------|-------|
| flag=1, non-sketch | `[7, 8]` | 2 |
| flag=1, sketch (subtype=3) | `[4, 7, 8]` | 3 |
| flag=0, non-sketch | `[1, 2, 3, 6, 7, 8]` | 6 |
| flag=0, sketch (subtype=3) | `[1, 2, 3, 4, 6, 7, 8]` | 7 |
| allthatapply | `[8]` | 1 |
| pointstealer | `[5]` | 1 |

### Explanation

For **flag=1 questions** (with VGP resources), the visual resource provides the question context, so only the subject/category text references are needed (types 7, 8).

For **flag=0 questions** (text-only), additional text block labels are needed because there's no VGP resource to convey the question visually. Types 1, 2, 3, 6 label the text blocks that serve roles otherwise filled by the multimedia resource.

---

## Sections 7 and 8: Sorted question-id index (variable size)

**Correction:** these are *not* Huffman tables (the Huffman tables are in the separate `.hdr`
file). `buzz_round_codec.parse_qak` decodes them losslessly: physically S8 is written before S7.

| Offset | Size | Type | Description |
|--------|------|------|-------------|
| +0 | 4 | u32 | first id (= ids[0]) |
| +4 | 4 | u32 | max id |
| +8 | 4 | u32 | number of checkpoints + 1 |
| +12 | 4 | u32 | absolute pointer to the separator/checkpoint table |
| +16 | 4 | u32 | id count |
| +20 | 4 | u32 | absolute pointer to the id list (= section + 24) |
| +24 | 8×N | (u32 id, u32 0) | **Sorted** question db ids (S8 = S1 db_ids) |
| … | 8 | (first id, 0) | Separator |
| … | 8×k | (u32 id, u32 index) | Checkpoint every 10 ids: `(ids[10], 10), (ids[20], 20)…` for fast lookup |

S7 is all zeros in standard packs. Because these tables only depend on the db ids, they stay valid
as long as ids are not added/removed/renumbered — editing text or media never needs to touch them.

---

## Section 9: Internal Metadata A (~40 bytes)

Contains internal pointers and counts. Structure varies but typically includes:
- Repeated count values (often matching the number of flag=0 questions)
- Internal pointers to other data within the section
- Language count

---

## Section 10: Internal Metadata B (~104 bytes)

Contains the Section 6 type count summary and block offset mapping.

| Offset | Size | Type | Description |
|--------|------|------|-------------|
| +0 | 4 | u32 | Number of languages (always 1 for single-language packs) |
| +4 | 4 | u32 | Number of type entries in Ref2 array |
| +8 | 4 | u32 | Ref1 count |
| +12 | 4 | u32 | Ref1 pointer (absolute offset) |
| +16 | 4 | u32 | Ref2 count (= number of unique Section 6 types) |
| +20 | 4 | u32 | Ref2 pointer (absolute offset, points to type count array) |

**Ref2 Array** (at offset +24): Pairs of `(u32 type_id, u32 count)` for each Section 6 type used.

**Ref1 Array** (at Ref1 pointer): Pairs of `(u32 type_id, u32 block_offset)` mapping text-only types to their block offset within a question:
- `(1, 0)` → type 1 at block offset 0 (question text)
- `(3, 2)` → type 3 at block offset 2 (correct answer)
- `(6, 4)` → type 6 at block offset 4 (wrong answer)

**NOTE**: Section 10 uses TEMPLATE values shared across all standard round types. The type counts `{1:115, 2:115, 3:115, 4:54, 6:115, 7:199, 8:199}` and ref1 mapping `[(1,0), (3,2), (6,4)]` are identical for all 7 standard rounds regardless of their actual question count.

---

## HST Block Allocation

The companion `.hst` file contains Huffman-compressed text blocks. The number and layout of blocks depends on the round type:

### Standard Rounds (6 blocks per question)

For each question `q` (0-indexed), blocks are at indices `q*6` through `q*6+5`:

| Block Index | Role | Section Reference |
|-------------|------|-------------------|
| `q*6 + 0` | **Question text** | Referenced by S1 byte offset |
| `q*6 + 1` | **Intro/bet text** | S3 type=1 (blk_idx = q*6+1) |
| `q*6 + 2` | **Correct answer** | S3 type=2 (blk_idx = q*6+2) |
| `q*6 + 3` | Wrong answer 1 | S4 position 0, type=5 (blk_idx = q*6+3) |
| `q*6 + 4` | Wrong answer 2 | S4 position 1, type=1 (blk_idx = q*6+4) |
| `q*6 + 5` | Wrong answer 3 | S4 position 2, type=1 (blk_idx = q*6+5) |

**⚠️ S4 position 3** has `blk_idx = (q+1)*6` which equals the NEXT question's question text. This is an overlap/sentinel, NOT a real answer.

**⚠️ The correct answer is in Section 3 (type=2), NOT in Section 4.** All S4 entries are wrong answers.

Applies to: `pointbuilder`, `fastestfinger`, `highstakes`, `stoptheclock`, `finalcountdown`, `passthebomb`, `piefight`

### allthatapply (5 blocks per question)

| Block Index | Role | Section Reference |
|-------------|------|-------------------|
| `q*5 + 0` | Question text | Referenced by S1 byte offset |
| `q*5 + 1` | Answer choice 1 (correct) | S3 type=1 |
| `q*5 + 2` | Answer choice 2 | S4 position 0 |
| `q*5 + 3` | Answer choice 3 | S4 position 1 |
| `q*5 + 4` | Answer choice 4 | S4 position 2 |

S4 position 3 overlaps with next question text (same sentinel pattern).

### pointstealer (2 blocks per question)

| Block Index | Role | Section Reference |
|-------------|------|-------------------|
| `q*2 + 0` | Question text | Referenced by S1 byte offset |
| `q*2 + 1` | Intro/bet text | S3 type=1 |

S3 type=2 and S4 entries cross-reference blocks from OTHER questions, creating an interconnected web for the point-stealing mechanic.

---

## HST Block Indexing Convention

- **Section 1** references blocks by **byte offset** into the compressed HST stream.
- **Sections 3 and 4** reference blocks by **1-based block index** (block index 1 = first text block in the HST).
- Block 0 in the sequential decompression order corresponds to the first question's question text.

---

## Round Type Comparison

| Round | Questions | flag=1 | flag=0 | Blocks/Q | S0 | S2 | S3/Q | S4/Q | S6 types |
|-------|-----------|--------|--------|----------|----|----|------|------|----------|
| pointbuilder | 199 | 84 | 115 | 6 | 31 | 84 | 2 | 4 | 1,2,3,4,6,7,8 |
| fastestfinger | 199 | 84 | 115 | 6 | — | 84 | 2 | 4 | 1,2,3,4,6,7,8 |
| highstakes | 54 | 24 | 30 | 6 | — | 24 | 2 | 4 | 1,2,3,4,6,7,8 |
| stoptheclock | 115 | 0 | 115 | 6 | 0 | 0 | 2 | 4 | 1,2,3,4,6,7,8 |
| finalcountdown | 115 | 0 | 115 | 6 | 0 | 0 | 2 | 4 | 1,2,3,4,6,7,8 |
| passthebomb | 115 | 0 | 115 | 6 | 0 | 0 | 2 | 4 | 1,2,3,4,6,7,8 |
| piefight | 115 | 0 | 115 | 6 | 0 | 0 | 2 | 4 | 1,2,3,4,6,7,8 |
| allthatapply | 18 | 0 | 18 | 5 | 0 | 0 | 1 | 4 | 8 |
| pointstealer | 28 | 0 | 28 | 2 | 43 | 0 | 2 | 4 | 5 |

---

## Ghidra-Discovered Constants

### Question Type Enum (at 0x4E7310)

> Values actually stored in S1 0x1C (original disc): **0** for pointbuilder, fastestfinger, highstakes,
> stoptheclock, finalcountdown, passthebomb, piefight; **8** allthatapply; **10** pointstealer.
> The "Rounds Using" column below predates this check and is partly wrong (e.g. IDENTIFIER).

| Value | Name | Rounds Using |
|-------|------|-------------|
| 0 | TRIVIA | stoptheclock, finalcountdown, passthebomb, piefight |
| 1 | BLANK | — |
| 2 | IDENTIFIER | pointbuilder, fastestfinger, highstakes |
| 3 | ORDER | — |
| 4 | COMPARISON | — |
| 5 | FACT | — |
| 6 | FICTION | — |
| 7 | REVEAL | — |
| 8 | ALLTHATAPPLY | allthatapply |
| 9 | MINEFIELD | — |
| 10 | SNAPPIC | — |
| 11 | SNAPTEXT | — |

### Resource Type Enum (offset +0x1D in Section 1 entry, also +0x3C in runtime)

| Value | Name |
|-------|------|
| 1 | Wave (audio) |
| 2 | Video |
| 3 | Picture |
| 4 | Text |
| 5 | Group |
| 6 | None |

> **⚠️ The S1 `resource_type` (+0x1D) is a sort criterion** (`QUORDER_QUESTIONBYPREFERREDRESOURCETYPE`),
> **not** the actual media type, which is in **Section 0** (+0x0C). S1 and S0 values are independent.
>
> **Media mapping through Section 0** (see [images.md](images.md)):
> - **type=3 (Picture)**: frame_index (S0 +0x0A) → `pics001.rsv` in VIDFRA.PAK (399 frames used; new frames can be appended)
> - **type=2 (Video)**: res_id_2 (S0 +0x04) → `Videos/{1000000+id2}.rsv` in VIDFRA.PAK (109 clips)
> - **type=1 (Wave)**: res_id_2 (S0 +0x04) → `Sound/{1000000+id2}.vgp` in SONGCLIP.PAK (66 clips)

### Resource Subtype (offset +0x1E)

| Value | Name |
|-------|------|
| 1 | General |
| 2 | Celebrity |
| 3 | Sketch |

### VGP Resource Matching

Format strings used by the script getters (all `sprintf(fmt, u32)`):

| Address | Format | Source field | Meaning |
|---|---|---|---|
| 0x4E7270 | `6%09d` | runtime `+0x24` (S3 type-1 u32) | Question voice |
| 0x4E7278 | `7%09d` | runtime `+0x2C` (S3 type-2 u32) | Segue voice (never shipped) |
| 0x4E72F8 | `2%09d` | runtime `+0x44` (S0 `res_id_2`) | Resource overdub voice |
| 0x4E7300 | `3%09d` | runtime `+0x48` (S0 `res_id_2`) | Resource segue voice |

---

## Internal Runtime Object (Ghidra)

Filled by `Qak_BuildQuestion` (0x1C2450). **[V]** = setter verified in the ELF, **[D]** = from the
older getter-only analysis.

| Offset | Size | Source | Getter / note |
|--------|------|--------|---------------|
| +0x08 | 4 | S1 0x00 db_id [V] | |
| +0x0C | 4 | S1 0x04 lang tag [V] | |
| +0x10 | 4 | S1 0x08 [V] | |
| +0x14 / +0x16 | 2+2 | S1 0x14 / 0x16 [V] | 0x1C1778 reads +0x16 [D] |
| +0x18 | 1 | S1 0x1C question type [V] | `Question_GetType` 0x1C17C8 |
| +0x19 / +0x1A | 1+1 | S1 0x1D / 0x1E [V] | |
| +0x1C | 2 | S1 0x1A flags [V] | `Question_GetFlags` 0x1C17C0 (bit 2 = pictures as answers [D]) |
| +0x1E | 2 | S5 difficulty [V] | |
| +0x20 | 2 | S3 type-1 block [V] | 0x1C17E0 |
| +0x24 | 4 | S3 type-1 voice id [V] | `Question_GetSpeechId` → `6%09d` |
| +0x28 | 2 | S3 type-2 block [V] | `Question_GetSegueTextBlock` |
| +0x2C | 4 | S3 type-2 voice id [V] | `Question_GetSegueSpeechId` → `7%09d` |
| +0x30 | 1 | S2 +2 [V] | |
| +0x34..+0x3F | | S0 entry [V] | +0x3A frame index, +0x3C resource type (`GetQuestionResourceType`) |
| +0x40/+0x44/+0x48 | 4 | S0 res_id_2 [V] | +0x44 → `2%09d`, +0x48 → `3%09d` |
| +0x70/+0x74 | 4+4 | S4 answers [V] | vector of 12-byte answer records |

---

## Example: Decoding a Question (Q[0] from pointbuilder)

```
Section 1 entry (36 bytes):
  hst_byte_offset = 1446
  lang_tag = "FRA\x00"
  vgp_speech_id = 1456
  s6_index = 0
  resource_index = 0
  flag = 1 (has VGP resource)
  resource_type = 3 (picture)
  resource_subtype = 3 (sketch)
  aspect_ratio = 3 (1×1)

Section 6 types [0:3] = [4, 7, 8]
  → type 4 = sketch marker
  → type 7 → S3[0]: blk=1, type=1 (intro text)
  → type 8 → S3[1]: blk=2, type=2 (correct answer)

HST Block Layout:
  Block[0] (question): "COMMENT S'APPELLE LA CHANTEUSE DE CE GROUPE ?"
  Block[1] (intro):    "LA QUESTION QUI VIENT PORTE SUR UN GROUPE. COMBIEN ALLEZ-VOUS RISQUER ?"
  Block[2] (correct):  "DEBORAH HARRY"
  Block[3] (wrong 1):  "NICO"
  Block[4] (wrong 2):  "CYNDI LAUPER"
  Block[5] (wrong 3):  "PATTI SMITH"

VGP resource: "6000001456" (sketch of Blondie band)
Correct answer: DEBORAH HARRY (from S3 type=2)
Wrong answers: NICO, CYNDI LAUPER, PATTI SMITH (from S4)
```

---

## Outils de manipulation

### Building packs

`tools/analysis/resize_pack.py` rebuilds any standard round pack from a template pack (every section recomputed:
S1 run starts, S0/S2 resources, S3/S4 block indices, S6/S10 categories, S8 index, text files) and builds new packs:
`build_text_pack` (text, picture, sound and video questions) and `build_pointstealer_pack`. `check()` re-parses a pack
and verifies every run stays in range. Packs of 4 to 400 questions were validated in-game
([../experiments.md](../experiments.md), E2).

---

## The 9-section variant (Buzz! Escuela de Talentos, SCES-55213)

An older engine; same codec (`buzz_round_codec.parse_qak` / `build_qak`, `nsec` in the parsed dict), every pack of the
disc rebuilds byte for byte. Checked on the 20 packs of the disc and in the native port.

| | 11 sections (SCES-55386) | 9 sections (SCES-55213) |
|---|---|---|
| header 0x04 | `0x03EA` | `0x03E8` |
| header 0x08 | 11 | 9; index ends at 0x1C4 (first section) |
| 0x154 skin | empty | `SK_ESP` |
| physical order | S0 S1 S2 S3 S4 S5 S6 (align 4) S8 S7 S9 S10 | S0 S1 S2 S3 S4 S5 (align 4) S7 S6 S8 |
| S0 resource | 16 bytes | **20 bytes**: `id, id, id` (u32 ×3), u16 0, u16 **frame** (pics00x.rsv), type 3, 0x10, 1, 0; shared by questions (S2 rows point into it) |
| S1 language tag | `FRA\0` | 4 zero bytes |
| S1 runs | S6, S2, S3, S5, S4 | no S6 run: the fields shift by one u16 (table below) |
| S5 | difficulty (115) | a **category id** per question (232…257; the S8 index lists them) [inferred] |
| S6 | u16 block-role list | sorted index of **resource ids** (all levels up to this one) |
| S7 | id index (zeros) | sorted index of **question ids**: a superset of the pack's ids (cumulative over levels) |
| S8 | the pack's ids | sorted index of **category ids** |
| S9, S10 | metadata | absent |

The three indexes share the French S7/S8 layout (`first, max, nck, ptr_tail, count, ptr_list`, ids, separator,
checkpoints). Checkpoint rule of every original index of both discs: stride `isqrt(count)`, `count // stride - 1`
checkpoints `(ids[k*stride], k*stride)` (`buzz_round_codec.make_listsec`).

S1 entry (36 bytes), 9-section variant:

| Offset | Field |
|---|---|
| 0x00 | db id (= voice id: `ESPSPEAK.PAK/Sound/6%09d.vgp`) |
| 0x04 | 4 zero bytes |
| 0x08 | u16, sequential within a pack (unknown use, copied) |
| 0x0C | S2 start (0xFFFF = none) |
| 0x0E | S3 start |
| 0x10 | S5 start |
| 0x14 | `0x7FFE` |
| 0x16 | S4 start (0xFFFF = none) |
| 0x18 | u16 flags (8) |
| 0x1A | question type (enum of the French ELF): 0 trivia, 3 order, **5 fact, 6 fiction** (the answer of a *Realidad o ficción* statement, matches the explanations) |
| 0x1B | 1…6, probably the subject (*tema*: Ciencias, Historia, Geografía, Lengua…) [inferred] |
| 0x1C | level (1 in every y3 pack … 4 in y6) |
| 0x20–0x23 | S2, S3, S5, S4 counts |

Blocks per question: trivia and order 5 (question, then the 4 answers: correct first / items in the right order),
factfiction 2 (statement, explanation). S3: one row `[db id, 0, block of the question, 1]` (factfiction: a second row,
type 2, for the explanation); S4: 4 rows `[block, 5 = correct | 1]` (none in factfiction). Block references are
1-based, so S4 points to the 4 answers of its own question (no overlap with the next question).
`<level>_trivia_all` = `trivia_picture` + `trivia_nonasset` (same entries, same indexes; `tools/pack_edit.combine`).

---

*Reverse-engineered on Buzz! Le Plus Malin des Français (PS2, SCES-55386); sections 1, 3, 7/8 and the runtime question
object verified in the ELF with Ghidra 12.1.4 ([../engine/question-pipeline.md](../engine/question-pipeline.md)).*
