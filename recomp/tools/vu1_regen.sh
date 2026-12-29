#!/bin/bash
# Regenerates the recompiled VU1 blocks (port/vu1_recomp/vu1_blocks.cpp) from the block recordings in port/vu1/
# (PS2X_VU1_BLOCK_DUMP=port/vu1/blocks_<name>.bin while running the game or tools/vu1bench), then rebuilds.
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="$ROOT/ext/PS2Recomp/out/build-rt"
mkdir -p "$ROOT/port/vu1_recomp"
bash "$ROOT/tools/build_vu1recomp.sh" > /dev/null
"$B/vu1recomp" "$ROOT/port/vu1_recomp/vu1_blocks.cpp" "$ROOT"/port/vu1/blocks_*.bin
cmake -DPS2X_VU1_BLOCKS_SOURCE="$ROOT/port/vu1_recomp/vu1_blocks.cpp" "$B" > /dev/null
cmake --build "$B" -j"$(nproc)" --target ps2EntryRunner > "$ROOT/port/build_rt.log" 2>&1 \
  || { grep -E " error|undefined reference" "$ROOT/port/build_rt.log" | head; exit 1; }
echo "rebuilt with $(grep -c "^    static bool b_" "$ROOT/port/vu1_recomp/vu1_blocks.cpp") recompiled VU1 blocks"
