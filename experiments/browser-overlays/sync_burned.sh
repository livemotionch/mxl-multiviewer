#!/bin/bash
# Burned-in sync of one build (MV_BIN): 20 s raw capture of a 1080p50 head while the scenario
# changes tally and layouts, with the feed log; analyze_raw.py on the result.  OUT=name
cd "$(dirname "$0")"
P=~/venv/bin/python; R=$HOME/results; C=/dev/shm/cap; mkdir -p $R $C; OUT=${OUT:-sync-burned}
export LD_LIBRARY_PATH=$HOME/mxl-install/lib:$HOME/mxl/build/vcpkg_installed/x64-linux/lib
~/mv.sh burned 1920x1080p50 >/dev/null; sleep 3; $P scenario.py labels; $P scenario.py layout exp-2x2; sleep 4
FLOW=$(curl -s localhost:8110/api/v1/outputs | python3 -c 'import json,sys; print(json.load(sys.stdin)["outputs"][0]["video_flow_id"])')
$P scenario.py feedlog --seconds 26 --out $R/feed-$OUT.json > $R/feed-$OUT.txt &
$P scenario.py script --seconds 25 --out $R/script-$OUT.json &
sleep 1
FIRST=$(~/mv/build-tools/mxl-mv-encode --domain /dev/shm/mxl/mv --flow "$FLOW" --width 1920 --height 1080 --rate 50 --frames 1000 \
  --pipeline "appsrc name=src ! queue max-size-buffers=0 max-size-bytes=0 max-size-time=0 ! videoconvert n-threads=4 ! video/x-raw,format=I420 ! y4menc ! filesink location=$C/$OUT.y4m" \
  2>>$R/capture.log | python3 -c 'import json,sys; print(json.loads(sys.stdin.readline())["first_index"])')
wait
$P analyze_raw.py --y4m $C/$OUT.y4m --first-index $FIRST --feed $R/feed-$OUT.json --out $R/$OUT.json > $R/$OUT.txt 2>&1
rm -f $C/$OUT.y4m
cat $R/$OUT.txt
