# Text: `.hdr`, `.hst`, `.str`, `.adt` and the string table

Every round pack and the global `default` string table store their text the same way.
Codec: `tools/buzz_round_codec.py` (`parse_hdr`, `decode_hst`, `build_hdr`, `build_hst`, `build_str`, `parse_adt`, `build_adt`).

## Text blocks

Text is a list of **blocks** (UTF-16 code units), numbered from 1. A round pack has 6 blocks per question:

| Block | Content |
|---|---|
| 0 | question |
| 1 | intro (read before the question in some rounds, e.g. BetIt: « CETTE QUESTION PORTE SUR … ») |
| 2 | correct answer |
| 3–5 | wrong answers |

Pointstealer packs have 2 blocks per question (question, intro): their answers are pictures ([images.md](images.md)).

## `.hdr` — Huffman dictionary

`00 FF`, `nblocks` (u16), `total`, then pairs `(symbol u16 LE, frequency u32 BE)` until `00 FE`.
The game (`Huff_LoadHdr` 0x2B6A90, `Huff_BuildTree` 0x2B6C50) inserts the leaves in a multimap sorted by frequency
(ties: insertion order), repeatedly takes the two first free nodes (first = left = bit 0) and inserts the parent
**after** equal keys. `buzz_round_codec.build_tree` reproduces it exactly (heap with a sequence number), so text written
by these tools decodes identically in-game.

## `.hst` — compressed blocks

The blocks Huffman-coded back to back; each block ends with the symbol `0xFEFE` and is byte-aligned.

Engine behaviour that matters (all verified in the ELF):
- `StrTable_LoadHst_ScanBlocks` (0x2C5648) scans the file and writes one pointer per block found **without checking
  the array size** (`nblocks` from the `.hdr`): more blocks than `nblocks` = memory corruption, fewer = uninitialised
  pointers. **The block count must match `nblocks` exactly** (the audit checks it).
- `Huff_DecodeBlock_Unbounded` (0x2B6778) decodes until `0xFEFE` with no length limit.
- `StrTable_GetBlockPtr` (0x2C4160) has an infinite-loop bug when an index is not in the first chunk of a table
  (the iterator is never incremented): a classic "frozen on an animation" signature. Tables built here have one chunk.
- Glyphs: only characters already used by the original text are safe (`Font_EUR.rp2`); the audit flags others
  (`@ $ > | ^` were seen missing). Use `"` rather than `« »`.

## `.str` and `.adt`

- `.str`: the same blocks as UTF-16LE text joined with `\r\n` (the `default.str` table keeps a UTF-16 BOM).
- `.adt`: a tab-separated summary, one row per question: db id, asset id or `non-asset`, question and the 4
  answers (pointstealer rows list the 4 answer-picture ids). Not used for gameplay, kept consistent anyway.
  Encoding per edition (`text.adt_encoding`): cp1252 on SCES-55386, **UTF-8** on SCES-55213. The factfiction packs of
  SCES-55213 have a *flat* `.adt`: the header line, then one single line of `id\tresource\tstatement\t` triples, no
  trailing newline (`parse_adt_flat` / `build_adt_flat`).

## The `default` string table (menus, channel and theme names)

`FRAROUND.PAK/BOB/SK_FRA/Rounds/FRA/default.{str,hdr,hst,ndx}` holds every named UI string
(`ChannelNameKnowledge`, `SUBJECT_P52PEOPLEEVENTS`, `MenuCustomGame`…). Scripts read them with
`Text.GetTextFromNamedString(key)`.

`default.ndx` maps keys to blocks: UTF-8 (with BOM) lines `"<signed hash> <1-based block>\r\n"`. The hash (verified:
`Text.GetTextFromNamedString` → `HashString64` 0x127E68 → `FUN_0023b1c8`) is the standard CRC-32 with a final XOR of
`0xFABCDEF7`, case-sensitive:

```python
key_hash(key) = zlib.crc32(key.encode('latin1')) ^ 0x05432108
```

`tools/analysis/locstr_add.py` adds keys (new block appended) or changes existing ones; rebuilding the original table
with no change is byte-identical. Validated in-game: new channel and theme names (E4), `AUTRES MODES` (E12).
