#!/bin/bash
# Installs the APK, copies the disc data (once) and launches the game on the current adb device (emulator or TV).
# Usage: tools/android/run.sh [x86_64|arm64-v8a|armeabi-v7a] [--push]     logs: adb logcat -s ps2x raylib
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
ABI="${1:-x86_64}"
export PATH="$PATH:${ANDROID_HOME:-$HOME/Android/Sdk}/platform-tools"
D=/sdcard/Android/data/com.buzz.native/files/disc
adb install -r "${BUZZ_EXT:-$ROOT/ext/PS2Recomp}/out/build-android-$ABI/buzz.apk" | tail -1
if [ "${2:-}" = --push ] || ! adb shell test -f "$D/SCES_553.86"; then
  adb shell mkdir -p "$D"
  for f in "$ROOT"/disc/*; do
    case "$(basename "$f")" in ipu_in_*|gs_snap.bin|imgui.ini) continue;; esac
    # on the TCL TV, rewriting a file that is already present sometimes fails ("remote fchown failed"): replace it
    adb push "$f" "$D/" > /dev/null 2>&1 || { adb shell rm -rf "$D/$(basename "$f")"; adb push "$f" "$D/" > /dev/null; }
  done
  # pushed by the shell user: the app (another uid) must be able to read them and write the memory card
  adb shell "find $D -type d -exec chmod 777 {} + ; find $D -type f -exec chmod 666 {} +"
fi
adb shell am force-stop com.buzz.native
adb shell am start -n com.buzz.native/android.app.NativeActivity > /dev/null && echo "launched"
