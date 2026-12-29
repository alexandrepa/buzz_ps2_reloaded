#!/bin/bash
# Unit tests (tests/run_*.sh) and replay of the captures (.h/caps) on aarch64, under qemu, in the buzz-arm64 container.
# Prerequisite: tools/arm/build.sh ps2_runtime ps2_iop. The test scripts are rewritten on the fly: cross compiler,
# sse2neon instead of -march=native, build-arm64 instead of build-rt, run through qemu-aarch64.
# The replay uses the software rasterizer (no OpenGL under qemu): it mostly checks the VU1 packets.
# Usage: tools/arm/test.sh [filter...]     BUZZ_ARM=armhf: AArch32 under qemu-arm (build-armhf, logs in .h/armhf)
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
ARCH="${BUZZ_ARM:-arm64}"
X=(); [ -n "${DISPLAY:-}" ] && X=(-e DISPLAY -e LIBGL_ALWAYS_SOFTWARE=1 -v /tmp/.X11-unix:/tmp/.X11-unix); [ -n "${XAUTHORITY:-}" ] && X+=(-e XAUTHORITY -v "$XAUTHORITY:$XAUTHORITY:ro")
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp "${X[@]}" -v "$ROOT:$ROOT" -w "$ROOT" buzz-$ARCH bash -c '
ROOT='"'$ROOT'"'; ARCH='"'$ARCH'"'; B=$ROOT/ext/PS2Recomp/out/build-$ARCH
if [ $ARCH = armhf ]; then T=$ROOT/.h/armhf; QEMU="qemu-arm -L /usr/arm-linux-gnueabihf"; CXX=arm-linux-gnueabihf-g++; MF="-mcpu=cortex-a73 -mfpu=neon-fp-armv8"
else T=$ROOT/.h/arm; QEMU="qemu-aarch64 -L /usr/aarch64-linux-gnu"; CXX=aarch64-linux-gnu-g++; MF="-march=armv8-a+crc+crypto"; fi
mkdir -p $T
cat > $T/sub.sed <<SED
1a ROOT=$ROOT
s#^ROOT=.*dirname.*##
s#\\b(c|g)\\+\\+ #$CXX #
s#-march=native#$MF -DUSE_SSE2NEON -I$B/_deps/sse2neon-src#
s#out/build-rt#out/build-$ARCH#g
s#out/build-$ARCH/_deps/raylib-src#out/build-rt/_deps/raylib-src#g
s#\\\$B/_deps/raylib-src#$ROOT/ext/PS2Recomp/out/build-rt/_deps/raylib-src#g
s#(^|[^o] )"\\\$B/([A-Za-z0-9_]+_test)"#\\1$QEMU "\\\$B/\\2"#
s#-lOpenGL -lGLX#-lGL#
s#&& (/tmp/buzz_test_[A-Za-z0-9_]+)#\\&\\& $QEMU \\1#
SED
fail=0
for t in $ROOT/tests/run_*.sh; do
  n=$(basename $t .sh); n=${n#run_}
  if [ $# -gt 0 ]; then m=0; for f in "$@"; do [[ $n == *$f* ]] && m=1; done; [ $m = 1 ] || continue; fi
  sed -E -f $T/sub.sed $t > $T/$n.sh
  out=$(bash $T/$n.sh 2>&1); rc=$?; echo "$out" > $T/$n.log; if [ $rc = 0 ]; then echo "OK $n: $(tail -1 <<<"$out" | cut -c1-90)"; else fail=1; echo "FAIL $n: $(grep -m3 -E "error|FAIL|Error|mismatch" <<<"$out" | tr "\n" " " | cut -c1-200)"; fi
done
if [ $# -eq 0 ]; then
  sed -E -f $T/sub.sed $ROOT/tools/rwcap/build.sh | sed "s#| head -30##" > $T/gsreplay.sh
  if bash $T/gsreplay.sh > $T/gsreplay.log 2>&1; then
    for gs in $ROOT/.h/caps/*.gs; do
      n=$(basename $gs .gs)
      $QEMU $B/gsreplay $gs --vu ${gs%.gs}.vu ${DISPLAY:+--gpu} > $T/replay_$n.log 2>&1
      echo "replay $n: $(grep -v "^INFO\|^WARNING" $T/replay_$n.log | tail -3 | tr "\n" " " | cut -c1-220)"
    done
  else fail=1; echo "FAIL gsreplay: $(grep -m3 error $T/gsreplay.log)"; fi
fi
exit $fail
' bash "$@"
