#!/bin/bash
# What the overlay costs when nothing in it moves: exp-4x4 with and without meters, both
# builds, burned-in, 1080p50. BASE/CPU as in bench_ab.sh.
cd "$(dirname "$0")"
P=~/venv/bin/python; OUT=${OUT:-$HOME/results/meters.jsonl}; : > "$OUT"
for B in base cpu; do
  BIN=$BASE; [ $B = cpu ] && BIN=$CPU
  MV_BIN=$BIN ~/mv.sh burned 1920x1080p50 >/dev/null; sleep 2; $P scenario.py labels; $P scenario.py tally 1,2
  for L in exp-4x4 exp-4x4-nometers; do
    $P scenario.py layout $L; sleep 5
    $P measure.py --pid "$(pgrep -x mxl-multiviewer)" --seconds 20 --metrics http://127.0.0.1:8110/metrics --label "$B burned 1920x1080p50 $L" >> "$OUT"
  done
done
