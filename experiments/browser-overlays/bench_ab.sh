#!/bin/bash
# A/B of two builds, interleaved per case so host drift hits both alike:
# {1080p50, 540p50} x 4 layouts x {base, cpu} x {burned, mosaic}; 5 s settle, 20 s measured.
#   BASE=~/mv-base/build/mxl-multiviewer CPU=~/mv/build/mxl-multiviewer bench_ab.sh
cd "$(dirname "$0")"
P=~/venv/bin/python
OUT=${OUT:-$HOME/results/ab.jsonl}; mkdir -p "$(dirname "$OUT")"; : > "$OUT"
for F in 1920x1080p50 960x540p50; do
  for L in exp-2x2 exp-3x3 exp-4x4 exp-2+8; do
    for B in base cpu; do
      BIN=$BASE; [ $B = cpu ] && BIN=$CPU
      for M in burned mosaic; do
        MV_BIN=$BIN ~/mv.sh $M $F >/dev/null; sleep 2; $P scenario.py labels; $P scenario.py tally 1,2; $P scenario.py layout $L; sleep 5
        $P measure.py --pid "$(pgrep -x mxl-multiviewer)" --seconds 20 --metrics http://127.0.0.1:8110/metrics --label "$B $M $F $L" >> "$OUT"
      done
    done
  done
done
echo AB_DONE >> "$OUT"
