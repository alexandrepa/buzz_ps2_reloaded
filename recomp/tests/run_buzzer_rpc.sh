#!/bin/bash
# Native BUZZER.IRX: RPC replies with two Buzz! sets (default, 8 players) and with PS2X_BUZZ_SETS=1.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="${BUZZ_BUILD:-${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-rt}"
I="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xIOP"
c++ -std=gnu++20 -O2 -I"$I/include" -I"$I/src" -I"$I/src/modules" "$ROOT/tests/buzzer_rpc.cpp" "$I/src/modules/buzzer.cpp" \
    -o "$B/buzzer_rpc_test"
"$B/buzzer_rpc_test" 2
PS2X_BUZZ_SETS=1 "$B/buzzer_rpc_test" 1
