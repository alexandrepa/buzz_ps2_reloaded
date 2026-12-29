#!/bin/bash
# Reproduce render-target alias corruption against the incremental runtime library.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="${BUZZ_BUILD:-${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-rt}"
R="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xRuntime"
c++ -std=gnu++20 -O2 -march=native -DNDEBUG -DPS2_RUNTIME_LOGS=1 -I"$R/include" -I"$R/src/lib/Kernel" \
  -I"$B/_deps/raylib-src/src" -I"${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xIOP/include" \
  "$ROOT/tests/gpu_alias.cpp" -o "$B/gpu_alias_test" \
  "$B/ps2xRuntime/libps2_runtime.a" "$B/ps2xRuntime/librlImGui.a" "$B/ps2xRuntime/libimgui.a" \
  -lavcodec -lavformat -lavutil -lswresample -lswscale "$B/ps2xIOP/libps2_iop.a" \
  "$B/_deps/raylib-build/raylib/libraylib.a" -lm -lpthread -lOpenGL -lGLX -ldl 2>&1
# the exact path: native resolution (the game runtime defaults to an upscaled progressive one)
PS2X_GS_SCALE="${PS2X_GS_SCALE:-1}" PS2X_GS_PROGRESSIVE="${PS2X_GS_PROGRESSIVE:-0}" "$B/gpu_alias_test"
