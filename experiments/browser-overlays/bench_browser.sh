#!/bin/bash
# WebRTC + Chrome on the VM (headless, GPU off): sync runs and rendering CPU. Results in ~/results/browser.
cd "$(dirname "$0")"
P=~/venv/bin/python
export LD_LIBRARY_PATH=$HOME/mxl-install/lib:$HOME/mxl/build/vcpkg_installed/x64-linux/lib
R=$HOME/results/browser; mkdir -p $R
flow() { curl -s localhost:8110/api/v1/outputs | python3 -c 'import json,sys; print(json.load(sys.stdin)["outputs"][0]["video_flow_id"])'; }
start_encoder() { # w h kbps
  pkill -f mxl-mv-encode; sleep 0.5
  nohup ~/mv/build-tools/mxl-mv-encode --domain /dev/shm/mxl/mv --flow "$(flow)" --width $1 --height $2 --rate 50 \
    --pipeline "appsrc name=src ! queue leaky=downstream max-size-buffers=4 ! videoconvert n-threads=4 ! video/x-raw,format=I420 ! x264enc tune=zerolatency speed-preset=veryfast bitrate=$3 key-int-max=50 bframes=0 threads=4 ! video/x-h264,profile=constrained-baseline ! rtph264pay name=pay pt=96 config-interval=-1 mtu=1200 aggregate-mode=zero-latency ! udpsink host=127.0.0.1 port=5004 sync=false" \
    > $R/encoder.out 2>> $R/encoder.log &
  sleep 2
}
pkill -f "python3 serve.py"; sleep 0.5; nohup /usr/bin/python3 serve.py > $R/serve.log 2>&1 & sleep 1
B="http://127.0.0.1:8080/"
# --- sync, mosaic-only, 1080p ---
~/mv.sh mosaic 1920x1080p50 >/dev/null; sleep 3; $P scenario.py labels; $P scenario.py layout exp-2x2; start_encoder 1920 1080 6000
for V in "align=1" "align=0" "align=1&hold=0"; do
  $P scenario.py script --seconds 50 --out $R/script-$V.json &
  $P browser.py --url "$B?probe=1&$V" --seconds 40 --warmup 4 --out "$R/sync-$V.json" >> $R/sync.txt
  wait
done
# --- rendering CPU: static 4x4 with tally, both window sizes, overlay on and off ---
$P scenario.py labels; $P scenario.py tally 1,2; $P scenario.py layout exp-4x4; sleep 2
for S in 1920x1080 640x360; do for O in 1 0; do
  $P browser.py --url "$B?overlay=$O" --size $S --seconds 20 --out "$R/cpu-mosaic-$S-overlay$O.json" --screenshot "$R/shot-mosaic-$S-overlay$O.png" >> $R/cpu.txt
done; done
echo "encoder mosaic: $(ps -o %cpu= -p $(pgrep -f mxl-mv-encode))" >> $R/cpu.txt
# --- burned-in for comparison (video only) ---
~/mv.sh burned 1920x1080p50 >/dev/null; sleep 3; $P scenario.py labels; $P scenario.py tally 1,2; $P scenario.py layout exp-4x4; start_encoder 1920 1080 6000; sleep 3
for S in 1920x1080 640x360; do
  $P browser.py --url "$B?overlay=0" --size $S --seconds 20 --out "$R/cpu-burned-$S.json" --screenshot "$R/shot-burned-$S.png" >> $R/cpu.txt
done
echo "encoder burned: $(ps -o %cpu= -p $(pgrep -f mxl-mv-encode))" >> $R/cpu.txt
echo BROWSER_DONE >> $R/cpu.txt
