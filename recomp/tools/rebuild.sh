#!/bin/bash
# Incremental rebuild of the native Buzz runner:
#   functions.csv -> ps2_recomp (port/staging) -> sync_output.py (port/output, only changed files)
#   -> cmake build with ccache, no unity batches (one changed file = one recompiled file).
# Usage: [BUZZ_BUILD_JOBS=8] [BUZZ_EXT=… BUZZ_BUILD=…] [BUZZ_GAME_DIR=…] tools/rebuild.sh [--no-recomp]
# BUZZ_GAME_DIR: game folder (port/ and disc/, docs/NEW_GAME.md); defaults to this repo (the French game, paths unchanged);
# another game has its own build tree (default ext/PS2Recomp/out/build-rt-<folder name>).
# Build log: $BUILD/build_rt.log (one per tree, see tools/lane). port/staging and port/output are shared: the
# recompile step takes /tmp/buzz-recomp.lock.
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
EXT="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}"
GAME="$(cd "${BUZZ_GAME_DIR:-$ROOT}" && pwd)"
PORT="$GAME/port"
if [ "$GAME" = "$ROOT" ]; then BUILD="${BUZZ_BUILD:-$EXT/out/build-rt}"; else BUILD="${BUZZ_BUILD:-$EXT/out/build-rt-$(basename "$GAME")}"; fi
export BUZZ_GAME_DIR="$GAME"   # tools/r2/r2pass.py, tools/rwcpu/gen.py
export CCACHE_DIR="$ROOT/.ccache" CCACHE_MAXSIZE=30G \
       CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime
# Lane trees (ext/PS2Recomp-Vn): relative paths and no cwd in the hash, so the lanes share their ccache entries.
[ "$EXT" != "$ROOT/ext/PS2Recomp" ] && export CCACHE_BASEDIR="$ROOT/ext" CCACHE_NOHASHDIR=1
RECOMP="$EXT/out/build/ps2xRecomp/ps2_recomp"
[ -x "$RECOMP" ] || RECOMP="$ROOT/ext/PS2Recomp/out/build/ps2xRecomp/ps2_recomp"
# Fresh clone: derive the recompiler configuration of the reference game (configure_stubs.sh writes it for a new game)
if [ ! -f "$PORT/buzz_ghidra.toml.staging" ] && [ "$GAME" = "$ROOT" ]; then
  elf="$ROOT/game/SCES_553.86"; [ -f "$elf" ] || elf="$ROOT/disc/SCES_553.86"
  [ -f "$elf" ] || { echo "game ELF not found: put your disc in disc/ (README.md, \"Set up your disc\")" >&2; exit 1; }
  sed -E "s#^input = .*#input = \"$elf\"#; s#^output = .*#output = \"$PORT/staging\"#; s#^ghidra_output = .*#ghidra_output = \"$PORT/functions.csv\"#" \
    "$PORT/buzz_ghidra.toml" > "$PORT/buzz_ghidra.toml.staging"
fi
# Links the runtime build expects (gitignored on the runtime branch): stable header stand-ins for the precompiled header
# (tools/sync_output.py) and, for the reference game, src/runner = the recompiled game (port/output)
for h in functions stubs; do
  [ -e "$EXT/ps2xRuntime/include/ps2_recompiled_$h.h" ] || ln -sfn "$ROOT/port/pch/ps2_recompiled_$h.h" "$EXT/ps2xRuntime/include/ps2_recompiled_$h.h"
done
if [ "$GAME" = "$ROOT" ] && [ ! -e "$EXT/ps2xRuntime/src/runner" ]; then mkdir -p "$PORT/output"; ln -sfn "$PORT/output" "$EXT/ps2xRuntime/src/runner"; fi
if [ "$1" != "--no-recomp" ]; then
  exec 8> /tmp/buzz-recomp.lock; flock 8
  mkdir -p "$PORT/staging"; find "$PORT/staging/" -mindepth 1 -delete   # emptied, not removed: it may be a link
  t=$(date +%s)
  "$RECOMP" "$PORT/buzz_ghidra.toml.staging" > "$PORT/recomp.log" 2>&1 \
    || { grep "\[error\]" "$PORT/recomp.log" | head; exit 1; }
  python3 "$ROOT/tools/sync_output.py" "$PORT/staging" "$PORT/src_fns" "$PORT/output"
  echo "recompile + sync: $(( $(date +%s) - t )) s"
  flock -u 8
fi
# native versions of hot guest functions (PS2X_RWCPU): generated from port/src_fns, written only if changed
# (R2 prototype, PS2X_RWCPU=3: only with RWCPU_R2_LIST=tools/rwcpu/r2.txt; superseded by tools/r2/r2pass.py)
# (the list holds French-game addresses: another game gets one only if RWCPU_LIST is given)
if [ "$GAME" = "$ROOT" ] || [ -n "${RWCPU_LIST:-}" ]; then
python3 "$ROOT/tools/rwcpu/gen.py" --out "$PORT/output/rw_cpu_gen.inc" ${RWCPU_R2_LIST:+--r2 "$RWCPU_R2_LIST"} \
  --list "${RWCPU_LIST:-$ROOT/tools/rwcpu/functions.txt}" \
  || echo "rwcpu: generation refused, PS2X_RWCPU has no effect (tools/rwcpu/README.md)"
fi
# R2 pass: the recompiled game rewritten with registers as local variables (port/r2_fns, batches repointed);
# BUZZ_R2=0: the batches use port/src_fns again
python3 "$ROOT/tools/r2/r2pass.py"
# another game: recompiled sources live outside src/runner; VU1 blocks are compiled only if it has some (else interpreter)
game_args=(); [ "$GAME" = "$ROOT" ] || game_args=(-DPS2X_RUNNER_DIR="$PORT/output")
if [ ! -f "$BUILD/.configured-incremental" ]; then
  cmake -S "$EXT" -B "$BUILD" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF \
    -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_RUNNER_UNITY_BUILD=OFF \
    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache \
    -DCMAKE_CXX_FLAGS=-march=native -DCMAKE_C_FLAGS=-march=native \
    -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O1 -g1 -DNDEBUG" -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O1 -g1 -DNDEBUG" \
    -DPS2X_VU1_BLOCKS_SOURCE="${BUZZ_VU1_BLOCKS:-$PORT/vu1_recomp/vu1_blocks.cpp}" "${game_args[@]}" > /dev/null
  touch "$BUILD/.configured-incremental"
fi
t=$(date +%s)
build_jobs=${BUZZ_BUILD_JOBS:-8}
if ! [[ "$build_jobs" =~ ^[1-9][0-9]*$ ]]; then
  echo "BUZZ_BUILD_JOBS must be a positive integer" >&2; exit 2
fi
if (( build_jobs > $(nproc) )); then build_jobs=$(nproc); fi
cmake --build "$BUILD" -j"$build_jobs" > "$BUILD/build_rt.log" 2>&1 \
  || { grep -E " error|undefined reference" "$BUILD/build_rt.log" | head; exit 1; }
echo "build: $(( $(date +%s) - t )) s"; ccache -s | grep -E "Hits|Misses" | head -3
