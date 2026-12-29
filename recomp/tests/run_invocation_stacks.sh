#!/bin/bash
# Exercise callback stack reuse with the real EE scheduler and runtime allocator.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="${BUZZ_BUILD:-${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-rt}"
R="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xRuntime"
c++ -std=gnu++20 -O2 -march=native -DNDEBUG -DPS2_RUNTIME_LOGS=1 -I"$R/include" -I"$R/src/lib/Kernel" \
  -I"$B/_deps/raylib-src/src" -I"${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xIOP/include" \
  "$ROOT/tests/invocation_stacks.cpp" -o "$B/invocation_stacks_test" \
  "$B/ps2xRuntime/libps2_runtime.a" "$B/ps2xRuntime/librlImGui.a" "$B/ps2xRuntime/libimgui.a" \
  -lavcodec -lavformat -lavutil -lswresample -lswscale "$B/ps2xIOP/libps2_iop.a" \
  "$B/_deps/raylib-build/raylib/libraylib.a" -lm -lpthread -lOpenGL -lGLX -ldl
"$B/invocation_stacks_test"
