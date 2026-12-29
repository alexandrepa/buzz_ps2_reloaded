# ghidra/ — reverse engineering the ELF

The game ELF (`SCES_553.86`) is stripped. This folder keeps what was learnt about it **as text**, so the Ghidra project
can be rebuilt from your own copy of the game and every finding survives.

| File | Content |
|---|---|
| `notes/symbols.tsv` | **source of truth**: ~220 named functions/data (`address<TAB>name<TAB>comment`, tags `[VERIFIED]` / `[INFERRED]`) |
| `notes/script_bindings_all.tsv` | every native function exposed to Lua: name, handler, registering call (from `tools/analysis/elf_script_bindings.py`) |
| `scripts/ApplySymbols.java` | applies `symbols.tsv` to the project |
| `scripts/Dump.java` | headless queries (decompile, xrefs, callers, callees, asm, scalars, ranges) |
| `ghidra.sh` | wrapper for all of the above |

Requirements: Ghidra 12.1.x, JDK 21, [ghidra-emotionengine-reloaded](https://github.com/chaoticgd/ghidra-emotionengine-reloaded)
installed **inside** `<ghidra>/Ghidra/Extensions/`, `GHIDRA_INSTALL_DIR` pointing to Ghidra.

```bash
ghidra/ghidra.sh init path/to/SCES_553.86      # once: import + analysis + apply the notes (project/ is git-ignored)
ghidra/ghidra.sh out.txt dec 0x1c2450          # queries, ~5 s each (the output file is appended to)
ghidra/ghidra.sh apply                         # after editing notes/symbols.tsv
ghidra/ghidra.sh gui                           # GUI: File > Open Project > ghidra/project/buzz.gpr
```

Don't run queries while the project is open in the GUI (project lock). Method and entry points:
[docs/reverse-engineering.md](../docs/reverse-engineering.md).
