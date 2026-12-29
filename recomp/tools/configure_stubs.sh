#!/bin/bash
# Regenerate [general].stubs of the PS2Recomp configs from scratch:
#   Ghidra export (kernel syscall wrappers) + ps2_analyzer SDK matches - port/stub_exclusions.txt + port/manual_stubs.toml
# BUZZ_GAME_DIR: folder of another game (docs/NEW_GAME.md); defaults to this repo (the French game). The (name)
# exclusions are the game's own if its port/ has them, else this repo's.
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
P="$(cd "${BUZZ_GAME_DIR:-$ROOT}" && pwd)/port"
EXF="$P/stub_exclusions.txt"; [ -f "$EXF" ] || EXF="$ROOT/port/stub_exclusions.txt"
EX=$(grep -v '^#' "$EXF" | grep . | paste -sd,)
cp "$P/buzz_ghidra.toml.bak_ghidra_only" "$P/buzz_ghidra.toml"
sed 's#port/output"#port/staging"#' "$P/buzz_ghidra.toml" > "$P/buzz_ghidra.toml.staging"
python3 "$ROOT/tools/merge_stubs.py" "$P/analyzer/analyzer.toml" "$P/buzz_ghidra.toml" "$P/buzz_ghidra.toml.staging" --exclude "$EX"
[ -f "$P/manual_stubs.toml" ] && python3 "$ROOT/tools/merge_stubs.py" "$P/manual_stubs.toml" "$P/buzz_ghidra.toml" "$P/buzz_ghidra.toml.staging"
true
