#!/bin/bash
# Captures of the head (y4m, consecutive grains) for the encoder comparison and the burned-in
# sync analysis. Results in ~/results.
cd "$(dirname "$0")"
P=~/venv/bin/python
export LD_LIBRARY_PATH=$HOME/mxl-install/lib:$HOME/mxl/build/vcpkg_installed/x64-linux/lib
R=$HOME/results; C=/dev/shm/cap; mkdir -p $R $C
flow() { curl -s localhost:8110/api/v1/outputs | python3 -c 'import json,sys; print(json.load(sys.stdin)["outputs"][0]["video_flow_id"])'; }
capture() { # file frames w h
  ~/mv/build-tools/mxl-mv-encode --domain /dev/shm/mxl/mv --flow "$(flow)" --width $3 --height $4 --rate 50 --frames $2 \
    --pipeline "appsrc name=src ! queue max-size-buffers=0 max-size-bytes=0 max-size-time=0 ! videoconvert n-threads=4 ! video/x-raw,format=I420 ! y4menc ! filesink location=$1" \
    2>>$R/capture.log | python3 -c 'import json,sys; print(json.loads(sys.stdin.readline())["first_index"])'
}
LAYOUT=${LAYOUT:-exp-4x4}
for F in 1920x1080p50 960x540p50; do
  W=${F%%x*}; H=${F#*x}; H=${H%p*}
  for M in burned mosaic; do
    ~/mv.sh $M $F >/dev/null; sleep 3; $P scenario.py labels; $P scenario.py tally 1,2; $P scenario.py layout $LAYOUT; sleep 5
    echo "$M $F $(capture $C/$M-$H.y4m 250 $W $H)" >> $R/captures.txt
  done
  B=$(grep "^burned $F" $R/captures.txt | tail -1 | cut -d' ' -f3); M=$(grep "^mosaic $F" $R/captures.txt | tail -1 | cut -d' ' -f3)
  $P video_quality.py --burned $C/burned-$H.y4m --burned-first $B --mosaic $C/mosaic-$H.y4m --mosaic-first $M --out $R/quality-$LAYOUT-$H.json \
    --bitrates $([ $H = 1080 ] && echo 1000,2000,4000,6000 || echo 500,1000,2000,3000) >> $R/quality.log 2>&1
done
# Burned-in sync: tally every 1.5 s and a layout switch every 4 s, 20 s captured with the feed log.
~/mv.sh burned 1920x1080p50 >/dev/null; sleep 3; $P scenario.py labels; $P scenario.py layout exp-2x2; sleep 4
$P scenario.py feedlog --seconds 26 --out $R/feed-sync-burned.json > $R/feed-sync-burned.txt &
$P scenario.py script --seconds 25 --out $R/script-sync-burned.json &
sleep 1
FIRST=$(capture $C/sync-burned.y4m 1000 1920 1080)
wait
$P analyze_raw.py --y4m $C/sync-burned.y4m --first-index $FIRST --feed $R/feed-sync-burned.json --out $R/sync-burned.json > $R/sync-burned.txt 2>&1
echo VIDEO_DONE >> $R/captures.txt
