#!/bin/bash
# usage: threadcpu.sh t0 dt [ENV=..] — per-thread CPU% of the runner between t0 and t0+dt seconds
SP=${BUZZ_WORK:-/tmp/buzz-dev}; mkdir -p $SP; HERE=$(cd "$(dirname "$0")" && pwd)
t0=$1; dt=$2; shift 2
TAILN=1 bash $HERE/run_menu.sh $SP/tc_run.log $((t0+dt+5)) "$@" > $SP/tc_out.txt &
sleep $t0
pid=$(pgrep -n ps2EntryRunner)
snap() { for t in /proc/$pid/task/*; do echo "$(basename $t) $(cat $t/comm) $(awk '{print $14+$15}' $t/stat)"; done; }
snap > $SP/tc_a.txt; sleep $dt; snap > $SP/tc_b.txt
wait
tk=$(getconf CLK_TCK)
join <(sort $SP/tc_a.txt) <(sort $SP/tc_b.txt) | awk -v dt=$dt -v tk=$tk '{d=($5-$3)/tk/dt*100; if (d>1) {printf "%-14s %5.0f%%\n", $2, d; tot+=d}} END{printf "total %.0f%%\n", tot}'
cat $SP/tc_out.txt | tail -1 | cut -c1-120
