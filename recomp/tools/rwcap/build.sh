#!/bin/bash
# Builds tools/rwcap/gsreplay and rwrender against the runtime library of the incremental build (run tools/rebuild.sh first).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
B="${BUZZ_BUILD:-${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-rt}"
R="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xRuntime"
c++ -std=gnu++20 -O2 -march=native -DNDEBUG -DPS2_RUNTIME_LOGS=1 -I"$R/include" -I"$R/src/lib/Kernel" \
  -I"$B/_deps/raylib-src/src" -I"${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xIOP/include" \
  "$ROOT/tools/rwcap/gsreplay.cpp" -o "$B/gsreplay" \
  "$B/ps2xRuntime/libps2_runtime.a" "$B/ps2xRuntime/librlImGui.a" "$B/ps2xRuntime/libimgui.a" \
  -lavcodec -lavformat -lavutil -lswresample -lswscale "$B/ps2xIOP/libps2_iop.a" \
  "$B/_deps/raylib-build/raylib/libraylib.a" -lm -lpthread -lOpenGL -lGLX -ldl 2>&1 | head -30
echo "built $B/gsreplay"
# the native RenderWare vertex stage on a capture (rw/rw_render.cpp, in the runtime library)
c++ -std=gnu++20 -O2 -march=native -DNDEBUG -DPS2_RUNTIME_LOGS=1 -I"$R/include" -I"$R/src/lib" -I"$R/src/lib/Kernel" \
  -I"$B/_deps/raylib-src/src" -I"${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xIOP/include" \
  "$ROOT/tools/rwcap/rwrender.cpp" -o "$B/rwrender" \
  "$B/ps2xRuntime/libps2_runtime.a" "$B/ps2xRuntime/librlImGui.a" "$B/ps2xRuntime/libimgui.a" \
  -lavcodec -lavformat -lavutil -lswresample -lswscale "$B/ps2xIOP/libps2_iop.a" \
  "$B/_deps/raylib-build/raylib/libraylib.a" -lm -lpthread -lOpenGL -lGLX -ldl 2>&1 | head -30
echo "built $B/rwrender"
# offline reader of the RenderWare trace captures (rwcap): header-only format shared with the runtime
c++ -std=gnu++20 -O2 -I"$R/src/lib" "$ROOT/tools/rwcap/rwtrace.cpp" -o "$B/rwtrace" 2>&1 | head -30
echo "built $B/rwtrace"
