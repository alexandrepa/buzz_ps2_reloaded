#!/bin/bash
# Prepares the PS2Recomp configuration of another disc (docs/NEW_GAME.md):
#   headless Ghidra export -> port/functions_ghidra.csv + port/buzz_ghidra.toml.bak_ghidra_only,
#   tools/find_functions.py --all-boundaries -> port/functions.csv, ps2_analyzer -> port/analyzer/analyzer.toml,
#   tools/configure_stubs.sh -> port/buzz_ghidra.toml{,.staging}.
# Usage: tools/new_game.sh GAME_DIR [--skip-ghidra]
#   GAME_DIR/disc: cdrom0: root (the ISO files, including SYSTEM.CNF and the ELF); port/ is created.
#   GHIDRA (default ~/ghidra_12.1.4_PUBLIC, with the ghidra-emotionengine-reloaded extension installed).
# Then: BUZZ_GAME_DIR=GAME_DIR tools/h build --recomp
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
G="$(cd "${1:?usage: tools/new_game.sh GAME_DIR [--skip-ghidra]}" && pwd)"
[ "$G" = "$ROOT" ] && { echo "the French game keeps its own configuration (port/ of this repo)"; exit 2; }
P="$G/port"; mkdir -p "$P/analyzer"
GHIDRA="${GHIDRA:-$HOME/ghidra_12.1.4_PUBLIC}"
EXT="$ROOT/ext/PS2Recomp"
# Boot ELF: BOOT2 = cdrom0:\SCES_552.13;1
elf=$(grep -a BOOT2 "$G/disc/SYSTEM.CNF" | sed -E 's/.*\\([^;]+);.*/\1/' | tr -d '\r')
ELF="$G/disc/$elf"; [ -f "$ELF" ] || { echo "ELF missing: $ELF"; exit 1; }
echo "game: $G (ELF $elf)"
t=$(date +%s)
if [ "${2:-}" != "--skip-ghidra" ]; then
  mkdir -p "$G/ghidra"
  "$GHIDRA/support/analyzeHeadless" "$G/ghidra" game -import "$ELF" -overwrite -processor "r5900:LE:32:default" \
    -scriptPath "$EXT/ps2xRecomp/tools/ghidra" -postScript ExportPS2Functions.java \
    "$P/buzz_ghidra.toml.ghidra" "$P/functions_ghidra.csv" > "$P/ghidra_export.log" 2>&1 \
    || { tail -5 "$P/ghidra_export.log"; exit 1; }
  # the script writes ghidra_output = the raw export; the recompiler reads the completed map
  sed "s#^ghidra_output = .*#ghidra_output = \"$P/functions.csv\"#" "$P/buzz_ghidra.toml.ghidra" \
    > "$P/buzz_ghidra.toml.bak_ghidra_only"
  rm "$P/buzz_ghidra.toml.ghidra"
  grep -o "Exported [0-9]* functions and [0-9]* executable labels" "$P/ghidra_export.log" | sed 's/^/ghidra: /'
  echo "ghidra: $(( $(date +%s) - t )) s"
fi
cp "$P/functions_ghidra.csv" "$P/functions.csv"
python3 "$ROOT/tools/find_functions.py" "$ELF" "$P/functions.csv" --all-boundaries | tail -1
(cd "$G" && "$EXT/out/build/ps2xAnalyzer/ps2_analyzer" "disc/$elf" port/analyzer/analyzer.toml > port/analyzer/analyzer.log 2>&1)
echo "ps2_analyzer: $(grep -c '@0x' "$P/analyzer/analyzer.toml") entries"
[ -f "$P/manual_stubs.toml" ] || python3 "$ROOT/tools/port/profile.py" "$ELF" --stubs "$P/manual_stubs.toml"
BUZZ_GAME_DIR="$G" bash "$ROOT/tools/configure_stubs.sh"
echo "stubs: $(grep -c '@0x' "$P/buzz_ghidra.toml"); functions: $(( $(wc -l < "$P/functions.csv") - 1 ))"
