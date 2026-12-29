#!/bin/bash
# usage: bench.sh label secs [ENV=..]  — average game fps over vsync lines with vu1-pairs/frame > 700k (heavy menu phase)
SP=${BUZZ_WORK:-/tmp/buzz-dev}; mkdir -p $SP; HERE=$(cd "$(dirname "$0")" && pwd)
label=$1; secs=$2; shift 2
TAILN=0 bash $HERE/run_menu.sh $SP/bench_$label.log $secs PS2X_VSYNC_LOG=30 "$@" > /dev/null
/usr/bin/grep -ao "game-frames/s=[0-9.]* gs-wait=[0-9]*% vu1-pairs/frame=[0-9]*" $SP/bench_$label.log | \
 awk -v l=$label -F'[= %]' '{fps=$2; w=$4; p=$7; if (p>700000){n++; s+=fps; ws+=w} if (p>100000 && p<=700000){m++; t+=fps}} END{printf "%s: heavy n=%d fps=%.2f gs-wait=%.0f%% | medium n=%d fps=%.2f\n", l, n, n?s/n:0, n?ws/n:0, m, m?t/m:0}'
