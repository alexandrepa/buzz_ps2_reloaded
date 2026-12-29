#!/bin/bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="${BUZZ_BUILD:-${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-rt}"
R="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xRuntime"
c++ -std=gnu++20 -O2 -march=native -I"$R/include" -I"$R/src/lib/vu" \
  "$ROOT/tests/vu_classifiers.cpp" -o "$B/vu_classifiers_test"
"$B/vu_classifiers_test"
