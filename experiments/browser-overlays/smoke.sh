#!/bin/bash
# Quick check of the WebRTC path: mosaic head, encoder, server, Chrome for 8 s.
cd "$(dirname "$0")"
P=~/venv/bin/python
export LD_LIBRARY_PATH=$HOME/mxl-install/lib:$HOME/mxl/build/vcpkg_installed/x64-linux/lib
R=$HOME/results/browser; mkdir -p $R
~/mv.sh ${MODE:-mosaic} 1920x1080p50 >/dev/null; sleep 3; $P scenario.py labels; $P scenario.py tally 1,2; $P scenario.py layout exp-4x4
FLOW=$(curl -s localhost:8110/api/v1/outputs | python3 -c 'import json,sys; print(json.load(sys.stdin)["outputs"][0]["video_flow_id"])')
pkill -f mxl-mv-encode; pkill -f "python3 serve.py"; sleep 0.5
nohup /usr/bin/python3 serve.py > $R/serve.log 2>&1 &
nohup ~/mv/build-tools/mxl-mv-encode --domain /dev/shm/mxl/mv --flow $FLOW --width 1920 --height 1080 --rate 50 --pipeline "appsrc name=src ! queue leaky=downstream max-size-buffers=4 ! videoconvert n-threads=4 ! video/x-raw,format=I420 ! x264enc tune=zerolatency speed-preset=veryfast bitrate=6000 key-int-max=50 bframes=0 threads=4 ! video/x-h264,profile=constrained-baseline ! rtph264pay name=pay pt=96 config-interval=-1 mtu=1200 aggregate-mode=zero-latency ! udpsink host=127.0.0.1 port=5004 sync=false" > $R/enc.out 2> $R/enc.log &
sleep 3; cat $R/enc.out; tail -2 $R/enc.log
timeout 90 $P browser.py --url "http://127.0.0.1:8080/?probe=1&hud=1" --seconds 8 --out /tmp/smoke.json --screenshot $R/smoke.png
tail -5 $R/serve.log
python3 -c '
import json; d=json.load(open("/tmp/smoke.json")); p=d["stats"]["presented"]; print(len(p)); print(p[-2:])'
