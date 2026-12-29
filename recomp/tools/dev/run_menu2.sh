#!/bin/bash
# usage: run_menu.sh logfile seconds [extra env assignments...]  — fresh memory card, scripted to the 3D menu
SP=${BUZZ_WORK:-/tmp/buzz-dev}; mkdir -p $SP; HERE=$(cd "$(dirname "$0")" && pwd)
log=$1; secs=$2; shift 2
rm -rf $SP/mc_${MCN:-test}; mkdir -p $SP/mc_${MCN:-test}
cd "$HERE/../../disc"
env PS2X_MC_ROOT=$SP/mc_${MCN:-test} PS2X_VSYNC_LOG=1 PS2X_BUZZ_SCRIPT="14:p1.orange,20:p1.orange,26:p1.blue" "$@" \
  stdbuf -oL timeout $secs ${BIN:-../ext/PS2Recomp/out/build-rt/ps2xRuntime/ps2EntryRunner} "$PWD/SCES_553.86" > $log 2>&1
echo "missing-target: $(/usr/bin/grep -ac missing-target $log)"
/usr/bin/grep -ao "game-frames/s=[0-9.]*[^\[]*\[vsync\] tick [0-9]*: [0-9.]* VBlank/s pc=0x[0-9a-f]*" $log | tail -${TAILN:-4}
