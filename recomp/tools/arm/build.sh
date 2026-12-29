#!/bin/bash
# Linux aarch64 cross build of the runner in the buzz-arm64 container (tools/arm/Dockerfile).
# Usage: tools/arm/build.sh [target...]     (default: ps2EntryRunner; output in ext/PS2Recomp/out/build-arm64)
#        BUZZ_ARM=armhf tools/arm/build.sh ...   AArch32 (Dockerfile.armhf, output in out/build-armhf)
# The repo is mounted at the same path: ps2xRuntime/src/runner is an absolute link to port/output.
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
EXT="$ROOT/ext/PS2Recomp"
ARCH="${BUZZ_ARM:-arm64}"   # arm64 (aarch64) or armhf (AArch32)
TC=aarch64; [ "$ARCH" = armhf ] && TC=armhf
B="$EXT/out/build-$ARCH"
DEPS="$EXT/out/build-rt/_deps"
targets=("${@:-ps2EntryRunner}")
DF=Dockerfile; [ "$ARCH" = armhf ] && DF=Dockerfile.armhf
docker image inspect buzz-$ARCH > /dev/null 2>&1 || docker build -t buzz-$ARCH -f "$ROOT/tools/arm/$DF" "$ROOT/tools/arm"
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -e CCACHE_DIR="$ROOT/.ccache-$ARCH" -e CCACHE_MAXSIZE=30G \
  -e CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime \
  -v "$ROOT:$ROOT" -w "$ROOT" buzz-$ARCH bash -c "
set -e
if [ ! -f '$B/.configured' ]; then
  cmake -S '$EXT' -B '$B' -G Ninja -DCMAKE_TOOLCHAIN_FILE='$ROOT/tools/arm/toolchain-$TC.cmake' \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF \
    -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_RUNNER_UNITY_BUILD=OFF \
    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache \
    -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' -DCMAKE_C_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
    -DFETCHCONTENT_SOURCE_DIR_RAYLIB='$DEPS/raylib-src' -DFETCHCONTENT_SOURCE_DIR_IMGUI='$DEPS/imgui-src' \
    -DFETCHCONTENT_SOURCE_DIR_RLIMGUI='$DEPS/rlimgui-src' \
    -DPS2X_VU1_BLOCKS_SOURCE='$ROOT/port/vu1_recomp/vu1_blocks.cpp'
  touch '$B/.configured'
fi
cmake --build '$B' -j\$(nproc) --target ${targets[*]} -- -k 0
"
