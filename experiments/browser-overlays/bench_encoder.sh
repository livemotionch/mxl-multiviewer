#!/bin/bash
# Encoder CPU (x264 veryfast zerolatency, as the preview) per mode and head size, 20 s each.
cd "$(dirname "$0")"
P=~/venv/bin/python; OUT=$HOME/results/encoder.jsonl; : > $OUT
for F in 1920x1080p50:6000 960x540p50:2000; do
  FMT=${F%%:*}; KB=${F##*:}; W=${FMT%%x*}; H=${FMT#*x}; H=${H%p*}
  for M in burned mosaic; do
    ~/mv.sh $M $FMT >/dev/null; sleep 3; $P scenario.py labels; $P scenario.py tally 1,2; $P scenario.py layout exp-4x4
    ./encoder.sh $W $H $KB >/dev/null; sleep 5
    $P measure.py --pid "$(pgrep -f build-tools/mxl-mv-encode)" --seconds 20 --label "encoder $M $FMT ${KB}k" >> $OUT
  done
done
pkill -f build-tools/mxl-mv-encode
echo ENC_DONE >> $OUT
