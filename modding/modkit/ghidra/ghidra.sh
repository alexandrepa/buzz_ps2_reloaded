#!/bin/bash
# Headless helper for the persistent Buzz Ghidra project.
#   ./ghidra.sh <out.txt> <mode> <args...>   run Dump.java (modes: dec, xref, xrefdec, callers, callees, asm, scalar, range)
#   ./ghidra.sh apply                        (re)apply notes/symbols.tsv to the project
#   ./ghidra.sh init <path/to/SCES_553.86>   create + auto-analyse the project from YOUR copy of the game ELF,
#                                            then apply notes/symbols.tsv (once, ~10 min)
#   ./ghidra.sh gui                          open Ghidra GUI (then File > Open Project > project/buzz.gpr)
# Requires Ghidra 12.1.x with ghidra-emotionengine-reloaded installed INSIDE Ghidra/Extensions.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
GHIDRA="${GHIDRA_INSTALL_DIR:-$HOME/ghidra_12.1.4_PUBLIC}"
PROJ="$HERE/project"; LOG="$HERE/last_run.log"
case "$1" in
  gui) exec "$GHIDRA/ghidraRun" ;;
  init)
    [ -f "$2" ] || { echo "usage: $0 init path/to/SCES_553.86"; exit 1; }
    mkdir -p "$PROJ"
    "$GHIDRA/support/analyzeHeadless" "$PROJ" buzz -import "$2" -processor r5900:LE:32:default -cspec default \
      > "$LOG" 2>&1 || { tail -30 "$LOG"; exit 1; }
    exec "$0" apply ;;
  apply)
    "$GHIDRA/support/analyzeHeadless" "$PROJ" buzz -process SCES_553.86 -noanalysis \
      -scriptPath "$HERE/scripts" -postScript ApplySymbols.java "$HERE/notes/symbols.tsv" > "$LOG" 2>&1 \
      && grep -h 'ApplySymbols:' "$LOG" || { tail -30 "$LOG"; exit 1; } ;;
  *)
    out="$(realpath -m "$1")"; shift
    "$GHIDRA/support/analyzeHeadless" "$PROJ" buzz -process SCES_553.86 -noanalysis -readOnly \
      -scriptPath "$HERE/scripts" -postScript Dump.java "$out" "$@" > "$LOG" 2>&1 \
      || { tail -30 "$LOG"; exit 1; }
    cat "$out" ;;
esac
