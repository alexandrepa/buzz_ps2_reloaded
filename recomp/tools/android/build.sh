#!/bin/bash
# Android build of the runner (native library, NativeActivity) and APK without Gradle.
# Usage: tools/android/build.sh [x86_64|arm64-v8a|armeabi-v7a]   (default x86_64, for the emulator)
# BUZZ_DEBUGGABLE=1: debuggable APK (stacks through debuggerd, simpleperf).
# armeabi-v7a: AArch32 of an ARMv8 core (TCL TV, Cortex-A73), NEON with FMA; BUZZ_MCPU changes the target core.
# Mali counters (PS2X_MALI_COUNTERS=1): libGPUCounters fetched at a pinned commit into ext/libGPUCounters (not in Git);
# BUZZ_MALI=0 to skip it.
# Output: ext/PS2Recomp/out/build-android-ABI/buzz.apk
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
EXT="${BUZZ_EXT:-$ROOT/ext/PS2Recomp}"   # tree of a parallel worktree: eval "$(tools/lane Vn)"
ABI="${1:-x86_64}"
SDK="${ANDROID_HOME:-$HOME/Android/Sdk}"
export PATH="$SDK/cmake/3.22.1/bin:$PATH"
NDK="$SDK/ndk/28.2.13676358"
BT="$SDK/build-tools/36.1.0"
B="$EXT/out/build-android-$ABI"
DEPS="$EXT/out/build-rt/_deps"
[ -d "$DEPS/raylib-src" ] || DEPS="$ROOT/ext/PS2Recomp/out/build-rt/_deps"   # worktree without a PC build
export CCACHE_DIR="$ROOT/.ccache-android" CCACHE_MAXSIZE=30G CCACHE_BASEDIR="$EXT" \
       CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime
# libGPUCounters (ARM, MIT license), never copied into the repos
HWC_URL=https://github.com/ARM-software/libGPUCounters.git
HWC_REV=847a04a1597d132a3746e9c6374d3977cea89a6d
HWC="$ROOT/ext/libGPUCounters"
MALI=()
if [ "${BUZZ_MALI:-1}" != 0 ]; then
  [ -d "$HWC/.git" ] || git clone -q "$HWC_URL" "$HWC"
  [ "$(git -C "$HWC" rev-parse HEAD)" = "$HWC_REV" ] || { git -C "$HWC" fetch -q origin "$HWC_REV" 2>/dev/null || true; git -C "$HWC" checkout -q "$HWC_REV"; }
  MALI=("-DPS2X_MALI_COUNTERS_DIR=$HWC")
else
  MALI=("-DPS2X_MALI_COUNTERS_DIR=")
fi
ARCHF=()
case "$ABI" in
  x86_64) F="-march=x86-64-v3" ;;
  armeabi-v7a) F="-mcpu=${BUZZ_MCPU:-cortex-a73} -mfpu=neon-fp-armv8" ;;
  *) F="" ;;
esac
[ -z "$F" ] || ARCHF=("-DCMAKE_C_FLAGS=$F" "-DCMAKE_CXX_FLAGS=$F")
if [ ! -f "$B/.configured" ]; then
  cmake -S "$EXT" -B "$B" -G Ninja -DCMAKE_MAKE_PROGRAM="$SDK/cmake/3.22.1/bin/ninja" -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$ABI" -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static \
    -DANDROID_CPP_FEATURES="rtti exceptions" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF \
    -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_RUNNER_UNITY_BUILD=OFF -DPS2X_ENABLE_SCCACHE=OFF \
    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache \
    -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O1 -g1 -DNDEBUG" -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O1 -g1 -DNDEBUG" \
    -DFETCHCONTENT_SOURCE_DIR_RAYLIB="$DEPS/raylib-src" \
    -DPS2X_DEFAULT_BOOT_ELF=/sdcard/Android/data/com.buzz.native/files/disc/SCES_553.86 \
    -DPS2X_VU1_BLOCKS_SOURCE="$ROOT/port/vu1_recomp/vu1_blocks.cpp"\
    "${ARCHF[@]}"
  touch "$B/.configured"
fi
grep -qx "PS2X_MALI_COUNTERS_DIR:PATH=${MALI[0]#-DPS2X_MALI_COUNTERS_DIR=}" "$B/CMakeCache.txt" || cmake "$B" "${MALI[@]}" > /dev/null
cmake --build "$B" -j"$(nproc)" --target ${BUZZ_TARGET:-ps2EntryRunner} -- -k 0
[ -z "${BUZZ_TARGET:-}" ] || exit 0
# APK: Android TV manifest, uncompressed library, debug signature
A="$B/apk"; rm -rf "$A"; mkdir -p "$A/lib/$ABI"
cp "$B/ps2xRuntime/libps2EntryRunner.so" "$A/lib/$ABI/"
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" --strip-debug "$A/lib/$ABI/libps2EntryRunner.so"
"$BT/aapt2" link -o "$A/base.apk" --manifest "$ROOT/tools/android/AndroidManifest.xml" \
  -I "$SDK/platforms/android-36/android.jar" --min-sdk-version 28 --target-sdk-version 34 \
  $([ -n "${BUZZ_DEBUGGABLE:-}" ] && echo --debug-mode)   # debuggable: debuggerd -b and simpleperf --app on the TV
(cd "$A" && zip -q -0 -r base.apk lib)
"$BT/zipalign" -f -P 16 4 "$A/base.apk" "$A/aligned.apk"
KS="$HOME/.android/debug.keystore"
[ -f "$KS" ] || keytool -genkeypair -keystore "$KS" -storepass android -keypass android -alias androiddebugkey \
  -keyalg RSA -validity 10000 -dname "CN=Android Debug,O=Android,C=US" > /dev/null
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --out "$B/buzz.apk" "$A/aligned.apk"
ls -la "$B/buzz.apk"
