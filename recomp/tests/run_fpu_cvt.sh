#!/bin/bash
# Compile and run the R5900 cvt.w.s unit test against the PS2Recomp runtime headers.
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
INC="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xRuntime/include"
g++ -std=c++20 -march=native -O1 -I"$INC" -I"$INC/runtime" -I"${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xRuntime/src/lib/Kernel" -I"${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xIOP/include" -I"${BUZZ_BUILD:-${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-rt}/_deps/raylib-src/src" \
    "$ROOT/tests/fpu_cvt.cpp" -o /tmp/buzz_test_fpu_cvt && /tmp/buzz_test_fpu_cvt
