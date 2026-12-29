#!/bin/bash
# Phone buzzers: QR codes of join addresses identical to Python's qrcode (level M, no border), WebSocket handshake.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="${BUZZ_BUILD:-${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-rt}"
R="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/ps2xRuntime"
c++ -std=gnu++20 -O2 -I"$R/src/lib" "$ROOT/tests/phone_core.cpp" "$R/src/lib/phone/phone_core.cpp" -o "$B/phone_core_test"
URLS=("http://192.168.1.41:8282/" "http://10.0.0.2:8282/" "http://172.16.254.199:65535/" "http://a/" \
      "http://192.168.100.200:8282/?p=1234567890abcdefghij" "$(printf 'x%.0s' $(seq 1 70))" "$(printf 'y%.0s' $(seq 1 106))")
"$B/phone_core_test" "${URLS[@]}" > "$B/phone_core_test.out"
python3 - "$B/phone_core_test.out" "${URLS[@]}" <<'PY'
import sys, qrcode
got = open(sys.argv[1]).read().split('--\n')
bad = 0
for i, url in enumerate(sys.argv[2:]):
  for mask in range(8):
    q = qrcode.QRCode(error_correction=qrcode.constants.ERROR_CORRECT_M, border=0, mask_pattern=mask)
    q.add_data(url.encode(), optimize=0); q.make(fit=True)
    ref = ''.join(''.join('1' if v else '0' for v in row) + '\n' for row in q.get_matrix())
    if ref != got[8 * i + mask]:
        bad += 1; print(f'FAIL QR {url!r} mask {mask} (version {q.version})')
print(f'phone_core: {8 * (len(sys.argv) - 2) - bad}/{8 * (len(sys.argv) - 2)} QR codes (address x mask) identical to qrcode, WebSocket handshake OK')
sys.exit(1 if bad else 0)
PY
