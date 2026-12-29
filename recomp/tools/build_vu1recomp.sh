#!/bin/bash
# Builds tools/vu1recomp (VU1 block generator) against the runtime library of the incremental build (run tools/rebuild.sh first).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="$ROOT/ext/PS2Recomp/out/build-rt"
R="$ROOT/ext/PS2Recomp/ps2xRuntime"
c++ -std=gnu++20 -O2 -march=native -DNDEBUG -DPS2_RUNTIME_LOGS=1 -I"$R/include" -I"$R/src/lib/Kernel" \
  -I"$B/_deps/raylib-src/src" -I"$ROOT/ext/PS2Recomp/ps2xIOP/include" \
  "$ROOT/tools/vu1recomp.cpp" -o "$B/vu1recomp" \
  "$B/ps2xRuntime/libps2_runtime.a" "$B/ps2xRuntime/librlImGui.a" "$B/ps2xRuntime/libimgui.a" \
  -lavcodec -lavformat -lavutil -lswresample -lswscale "$B/ps2xIOP/libps2_iop.a" \
  "$B/_deps/raylib-build/raylib/libraylib.a" -lm -lpthread -lOpenGL -lGLX -ldl 2>&1 | head -30
echo "built $B/vu1recomp"
