# How to investigate the game yourself

The method that produced everything in these docs, with the tools in this repository. The rule: **no claim without
evidence** — read it in the code, or see it happen in the game.

## 1. Look at the data first

| Question | Tool |
|---|---|
| What is in the ISO / a PAK? | `tools/buzz_iso_tool.py` (find files by ISO 9660 record, parse/build PAKs) |
| A question pack, field by field | `tools/buzz_round_codec.py` (`parse_qak`, `parse_hdr`, `decode_hst`, `parse_adt`) |
| A picture / a clip | `tools/rsv_extract.py`, `tools/rsv_tool.py decode_frame_to_png`, `tools/rsv_to_mp4.py` |
| A voice / a song clip | `tools/vgp_to_mp3.py` |
| A UI string | `tools/analysis/locstr_add.py ISO KEY` |
| Does my ISO respect what the engine expects? | `tools/analysis/buzz_iso_audit.py ORIGINAL MODDED` |

Statistics over all 20 themes × 8 rounds quickly show what is constant (S5 = 115, S1 0x16 = `0x7FFE` except
pointstealer) and what is an index or a count.

## 2. Read the scripts

Most behaviour is Lua ([engine/lua-scripting.md](engine/lua-scripting.md)):

```bash
python3 tools/analysis/clu_disasm.py --pak SCRIPTS.PAK Scripts/RoundTypes.clu --emit-lua     # call-list scripts
python3 tools/analysis/clu_disasm.py --pak SCRIPTS.PAK Scripts/MenuDefinition.clu --calls     # every call
java -jar third_party/unluac.jar MenuDefinition.clu > MenuDefinition.lua                      # full decompile
python3 tools/analysis/lua_scripts_index.py SCRIPTS.PAK SCES_553.86 out_dir/                  # index + reference
```

Typical questions answered this way: who includes a script, which game type a menu sets, which native a feature calls,
what a hidden menu contains, which round names a script tests (`IsCurrentRound('QuickFireQuiz')`).

## 3. Read the ELF (Ghidra)

`SCES_553.86` is a stripped MIPS R5900 ELF (~10 700 functions). Setup:

1. Ghidra 12.1.x + JDK 21 + the [ghidra-emotionengine-reloaded](https://github.com/chaoticgd/ghidra-emotionengine-reloaded)
   extension installed **inside** `<ghidra>/Ghidra/Extensions/` (headless mode ignores the per-user folder).
2. `export GHIDRA_INSTALL_DIR=...`, then `ghidra/ghidra.sh init path/to/SCES_553.86` (import, auto-analysis, then
   applies the ~220 names of `ghidra/notes/symbols.tsv`).

Queries take ~5 s each:

```bash
ghidra/ghidra.sh out.txt dec 0x1c2450              # decompile the function containing an address
ghidra/ghidra.sh out.txt xref 0x4dcb58             # who references an address (code or data)
ghidra/ghidra.sh out.txt callers 0x2b6778          # callers / callees
ghidra/ghidra.sh out.txt asm 0x2c4160              # disassembly
ghidra/ghidra.sh out.txt scalar 0x3ea 0xfefe       # instructions using these constants
ghidra/ghidra.sh out.txt range 0x1c4600 0x1c5400   # functions in a range
```

Ways in that worked:

- **From a script name to C++**: `tools/analysis/elf_script_bindings.py` gives the handler of every native
  (`GetQuestionPicturesAsAnswerFrameNumber` → 0x2017d8 → the pointstealer frame formula).
- **From a string**: find it with `strings -t x`, convert the file offset to an address, `xref` it
  (`"RSVStreamOpenMovie"` → the `Video` `luaL_Reg` table; `"Max4PlayersTeamplay"` → the team player mode).
- **From a constant**: `scalar` (`0x3EA` = QAK header check, `0xFEFE` = Huffman end of block).
- **From a running game**: freeze PC and stack return addresses from a savestate ([testing/autonomous-play.md](testing/autonomous-play.md)).

Record every confirmed name in `ghidra/notes/symbols.tsv` (`address<TAB>name<TAB>[VERIFIED] evidence`) and run
`ghidra/ghidra.sh apply`: the notes are the shared memory of the project, the Ghidra database is rebuilt from them.

## 4. Prove it in the game

Write the smallest change that would prove the hypothesis, build it (`build_content.py`, or a few lines with
`build_content.Paks` / `clu_disasm` / `resize_pack` — see `tools/experiments/` for two examples), play it with the
harness and look at the evidence. Then document it ([experiments.md](experiments.md)).
