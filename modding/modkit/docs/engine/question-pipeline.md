# How the ELF loads and shows a question

`SCES_553.86` is **stripped** (no symbols, no STABS): every name below was given by hand in Ghidra and is listed with
its evidence in [`ghidra/notes/symbols.tsv`](../../ghidra/notes/symbols.tsv) (`[VERIFIED]` = read in the decompiled or
disassembled code, `[INFERRED]` = from context).

```
FRAROUND.PAK ─ Pak_ParseCentralDirectory ─► name → entry (hashed, std::map)
   ├─ pXXXXsYY_<round>.qak ─ Qak_ValidateHeader (0x3EA) ─► Qak_Attach
   │      script "SetQuestionIntoCacheForCurrentIteration"
   │        └─► QuestionMgr_CacheQuestion ─► QuestionSource_Select
   │              └─► Qak_BuildQuestion(qak, i) ─► runtime Question object
   ├─ .hdr ─ Huff_LoadHdr ─► Huff_BuildTree
   └─ .hst ─ StrTable_LoadHst_ScanBlocks ─► block pointer array
            display: StrTable_GetString(id) ─► StrTable_GetBlockPtr ─► Huff_DecodeBlock_Unbounded
FRASPEAK.PAK  Sound/6%09d.vgp ◄── script GetCurrentQuestionSpeechId (Question +0x24)
VIDFRA.PAK    pics00x.rsv / Videos/*.rsv ◄── RSV_StreamOpenMovie / RSV_StreamShowFrame
```

Lua scripts (`SCRIPTS.PAK`) drive all of it through ~1 400 native functions ([lua-scripting.md](lua-scripting.md)).

## Building a question — `Qak_BuildQuestion` (0x1C2450)

1. `Qak_GetS1Entry(qak, i)`: the 36-byte S1 entry (bounded: 0 when out of range).
2. `Question_InitFromS1`: db id, language tag, type, subtype, flags…
3. The four count bytes of S1 drive the rest:

| S1 byte | Start index | Section | Effect |
|---|---|---|---|
| 0x20 `resource_count` | S1 0x0E | S2 → S0 | `Question_SetResourceFromS0` (+0x30..+0x48) |
| 0x21 `s3_count` | S1 0x10 | S3 | type 1 → voice +0x24 / block +0x20; type 2 → +0x2C / +0x28 |
| 0x23 `s4_count` | S1 0x18 | S4 | answers (vector +0x70); `S4.flags & 2` → an S0 resource |
| 0x22 `s5_count` | S1 0x12 | S5 | difficulty (+0x1E) |

`Qak_GetQuestionResourceLists` (0x1C3EA8) also uses S1 0x1F = number of S6 entries from S1 0x0C. Hence: 0x20 is a
**resource count** (not a flag), 0x1F is the **S6 count** (not an aspect ratio), S1 0x00 is the **db id** (not an HST
offset), S7/S8 are a **sorted db-id index** (not Huffman tables). Full layout: [../formats/questions.md](../formats/questions.md).

Voice file names: `GetCurrentQuestionSpeechId` (0x200F10, +0x24, `"6%09d"`), `GetCurrentQuestionSequeSpeechId`
(+0x2C, `"7%09d"`), `GetResourceOverdubSpeechId` (+0x44, `"2%09d"`), `GetResourceSegueSpeechId` (+0x48, `"3%09d"`).

## Rounds, themes and game types (the part that decides what is played)

- A **game type** (`AddGame` in `GameSetup.clu`) has a plan (`AddGamePlanRounds`) and a player mode
  (`Max4Players`, `Max4PlayersTeamplay`, …). `SetGameTypeName(name)` looks it up by exact name.
- A game type only plays themes that have **`AddRound` rows with its name** in `RoundSetup.clu`
  (`AddRound(id, game, channel, roundType, SUBJECT_key, PACK0001, file, plan, event, nb, x1, x2, voice)`):
  with no rows, the game loads, shows the intro and returns to the menu (found on the hidden modes, E13).
- **Every round file must be declared as a data package** in `PS3RoundPackages.clu` (`PackageData.NewPackage(name)` +
  `PackageData.AddRoundFile(n, 0, name, name)`); an undeclared file leaves the game on the loading screen forever.
- `nb` = questions in the round (validated E6); the engine loops a pack that has fewer questions.
- Game ids must be unique: the retail `StopTheClockOnly` reuses id 1400 of `PointBuilderOnly` and their plans mix (E16).

## Engine bugs and limits worth knowing

| Where | What |
|---|---|
| `StrTable_GetBlockPtr` 0x2C4160 | infinite loop when an index is outside the first chunk (iterator never incremented) |
| `StrTable_LoadHst_ScanBlocks` 0x2C5648 | writes one pointer per block found, without bounds: block count must equal `nblocks` |
| `Huff_DecodeBlock_Unbounded` 0x2B6778 | no length limit, stops only on `0xFEFE` |
| `Pak_ParseCentralDirectory` 0x240918 | compressed entries rejected |
| `RSV_OnHeaderLoaded` 0x2A63A0 | first frame at `(n*4 + 0x2F) & ~0xF`: unaligned frames freeze picture questions |

## The "frozen on an animation" bug (solved)

**Symptom:** after a question loads, the host stands in front of a black studio screen, animations keep playing, the
game never moves on. **Cause:** an older RSV writer put `pics001.rsv` frames right after the offset table
(`0x20 + 405*4 = 1652`, not 16-aligned) while the game expects them at 1664 and the IPU needs aligned frames: every
picture question froze, including untouched ones. `pics002` (3676 frames) was aligned by luck; video clips were fine.
**Fix:** pad the offset table, keep header bytes 0x14–0x1F (`rsv_tool.RSVFile.save`); repair built ISOs with
`repair_rsv_iso.py`; the audit's `media` check detects it. Found by playing automatically until the freeze reproduced
(see [../testing/autonomous-play.md](../testing/autonomous-play.md)).

## Diagnosing a freeze

The harness detects it (no new question for 120 s, still screen), saves two states and samples the EE registers. A
"logical" freeze (scripts waiting for a resource) leaves the PC in the main loop wait (`0x33A9FC`): then the **last
question read in RAM** points to the culprit. Otherwise map the PC with `ghidra/ghidra.sh out.txt dec 0x<PC>`:

| PC in | Meaning |
|---|---|
| 0x2C4160–0x2C41C4 | text index outside the first chunk |
| 0x2B6778–0x2B698C | invalid block pointer / tree ≠ stream |
| 0x2A3678–0x2A6100 (`RSV_*`) | picture/video (IPU) decoding |

Never test a fix by loading a savestate made with another ISO: RAM already holds the old data.

## Constants to find the code again

| Constant | Where |
|---|---|
| `0x3EA` | `Qak_ValidateHeader` (`.qak` header) |
| `0xFEFE` | `Huff_*` (end of block) |
| `0x02014B50` / `0x06054B50` | `Pak_ParseCentralDirectory` (ZIP) |
| `"6%09d"` 0x4E7270, `"7%09d"` 0x4E7278, `"2%09d"` 0x4E72F8, `"3%09d"` 0x4E7300, `"1%06d"` 0x4E72F0 | resource file names |
| `".qak"` 0x4D74E8 / 0x4D7B28 | `RoundFile_*` |
