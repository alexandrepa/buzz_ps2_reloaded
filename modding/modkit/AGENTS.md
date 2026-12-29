# Working on this repository (AI agents and humans)

This toolkit was built largely by an AI coding agent working autonomously: building ISOs, booting them in PCSX2,
playing them through the harness and reading the evidence. These are the rules that made that work.

## Ground rules

- **Never commit game data** (ISO, PAK, ELF, `.clu`, screenshots of the game, decompiled scripts). The user's dump
  lives in `game/` (git-ignored), builds go to `out/`.
- **The original ISO is read-only.** Every tool copies it; `build_content.py` refuses `output_iso == base_iso`.
- **No claim without evidence.** A behaviour is "verified" when read in the ELF/scripts or seen in-game. Write the
  evidence next to the claim (`ghidra/notes/symbols.tsv` tags `[VERIFIED]`/`[INFERRED]`, [docs/experiments.md](docs/experiments.md)).
- Before shipping an ISO: `python3 tools/analysis/buzz_iso_audit.py game/original.iso out/<iso>` (the builder does it).

- **Editions are data.** Paths, QAK variant, `.adt` encoding and features of a disc live in `editions/<family>/<serial>.yaml`;
  code asks the edition (`tools/editions.py`), never hard-codes `FRA`/`BOB/SK_FRA`. A change must keep every French
  example ISO identical byte for byte and every pack of every dump round-tripping (`tests/test_offline.py`).

## Facts that bite

- `.PAK` entries must be stored, never compressed; order does not matter.
- HST block count must equal HDR `nblocks`; text uses only glyphs the original text uses.
- RSV frames must be 16-byte aligned (`(n*4 + 0x2F) & ~0xF`) and end with `00 00 01 B0`.
- QAK S3 bytes 0..3 are one u32 voice id (`col0 | col1 << 16` → `<speech PAK>/Sound/6%09d.vgp`).
- SCES-55213 (9-section QAK): S0 entries are 20 bytes and shared, `trivia_all` = `trivia_picture` + `trivia_nonasset`.
- A new round file must be declared in `PS3RoundPackages.clu`, or the game loads forever.
- A game type only plays themes with `AddRound` rows in its name; game ids must be unique.
- `.clu` files may be plain-text Lua; check with `luac5.1 -p` before building.
- A Lua global does not survive from a menu script to the game: pass choices through the engine (game type name…).

## Testing in PCSX2 (see [docs/testing/autonomous-play.md](docs/testing/autonomous-play.md))

1. `boot_to_game.py ISO` (cold boot, saves slot 2), then `autoplay.py --continue-slot 2`; follow `runs/<date>/events.jsonl`.
2. Decide what proves the hypothesis before playing (db ids ≥ 100000 for generated questions, a pack name, a frame
   number, a question count, a numbered test card).
3. Never test a fix from a savestate made with another ISO; never rebuild an ISO PCSX2 has open; one harness at a
   time; wait on a PID, not a process name. After a game ends, the autoplayer may touch the memory card: check it.
4. The harness types into the PCSX2 window: the user must not use the keyboard meanwhile.

## Reverse engineering (see [docs/reverse-engineering.md](docs/reverse-engineering.md))

- `ghidra/ghidra.sh out.txt dec|xref|callers|callees|asm|scalar|range <addr>`; record names in
  `ghidra/notes/symbols.tsv` then `ghidra/ghidra.sh apply`.
- Natives: `tools/analysis/elf_script_bindings.py`; scripts: `clu_disasm.py --calls/--emit-lua`, unluac.

## Code style

Match the surrounding code: small scripts with a docstring that states the format/evidence, plain functions,
`argparse` CLIs, no hidden global state. Generated scripts carry a header comment saying which tool wrote them.
