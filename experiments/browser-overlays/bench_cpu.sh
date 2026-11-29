#!/bin/bash
# CPU matrix: {1920x1080p50, 960x540p50} x {burned, mosaic} x 4 layouts, 5 s settle, 20 s measured.
# Then feed variants at exp-4x4 1080p mosaic: off, json meters, binary meters.
cd "$(dirname "$0")"
P=~/venv/bin/python
OUT=${OUT:-$HOME/results/cpu.jsonl}
mkdir -p "$(dirname "$OUT")"; : > "$OUT"
run() { # mode format label
  ~/mv.sh "$1" "$2" >/dev/null; sleep 3; $P scenario.py labels
  for L in exp-2x2 exp-3x3 exp-4x4 exp-2+8; do
    $P scenario.py layout $L; sleep 5
    $P measure.py --pid "$(pgrep -x mxl-multiviewer)" --seconds 20 --metrics http://127.0.0.1:8110/metrics --label "$3 $1 $2 $L" >> "$OUT"
  done
}
for F in 1920x1080p50 960x540p50; do for M in burned mosaic; do run $M $F ""; done; done
for V in 0 json bin; do
  if [ $V = 0 ]; then export MV_FEED=0; unset MV_FEED_METERS; else export MV_FEED=1 MV_FEED_METERS=$V; fi
  ~/mv.sh mosaic 1920x1080p50 >/dev/null; sleep 3; $P scenario.py labels; $P scenario.py layout exp-4x4; sleep 5
  $P measure.py --pid "$(pgrep -x mxl-multiviewer)" --seconds 20 --metrics http://127.0.0.1:8110/metrics --label "feed=$V mosaic 1920x1080p50 exp-4x4" >> "$OUT"
done
unset MV_FEED MV_FEED_METERS
echo BENCH_DONE >> "$OUT"
