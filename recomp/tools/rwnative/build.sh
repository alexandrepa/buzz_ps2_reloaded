#!/bin/bash
# Builds tools/rwnative/vu1kick and rwverify against the runtime library of the incremental build (run tools/rebuild.sh first).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
B="${BUZZ_BUILD:-${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-rt}"
R="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xRuntime"
c++ -std=gnu++20 -O2 -march=native -DNDEBUG -DPS2_RUNTIME_LOGS=1 -I"$R/include" -I"$R/src/lib/Kernel" \
  -I"$B/_deps/raylib-src/src" -I"${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xIOP/include" \
  "$ROOT/tools/rwnative/vu1kick.cpp" -o "$B/vu1kick" \
  "$B/ps2xRuntime/libps2_runtime.a" "$B/ps2xRuntime/librlImGui.a" "$B/ps2xRuntime/libimgui.a" \
  -lavcodec -lavformat -lavutil -lswresample -lswscale "$B/ps2xIOP/libps2_iop.a" \
  "$B/_deps/raylib-build/raylib/libraylib.a" -lm -lpthread -lOpenGL -lGLX -ldl 2>&1 | head -30
c++ -std=gnu++20 -O2 -march=native -DNDEBUG -DPS2_RUNTIME_LOGS=1 -I"$R/include" -I"$R/src/lib/Kernel" \
  -I"$B/_deps/raylib-src/src" -I"${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xIOP/include" \
  "$ROOT/tools/rwnative/rwverify.cpp" -o "$B/rwverify" \
  "$B/ps2xRuntime/libps2_runtime.a" "$B/ps2xRuntime/librlImGui.a" "$B/ps2xRuntime/libimgui.a" \
  -lavcodec -lavformat -lavutil -lswresample -lswscale "$B/ps2xIOP/libps2_iop.a" \
  "$B/_deps/raylib-build/raylib/libraylib.a" -lm -lpthread -lOpenGL -lGLX -ldl 2>&1 | head -30
echo "built $B/vu1kick $B/rwverify"
