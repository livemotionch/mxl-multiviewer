#!/bin/bash
# encoder.sh W H KBPS - (re)start the H.264/RTP encoder of head 1 (to serve.py on udp 5004).
export LD_LIBRARY_PATH=$HOME/mxl-install/lib:$HOME/mxl/build/vcpkg_installed/x64-linux/lib
pkill -f build-tools/mxl-mv-encode; sleep 0.5
FLOW=$(curl -s localhost:8110/api/v1/outputs | python3 -c 'import json,sys; print(json.load(sys.stdin)["outputs"][0]["video_flow_id"])')
setsid nohup ~/mv/build-tools/mxl-mv-encode --domain /dev/shm/mxl/mv --flow $FLOW --width ${1:-1920} --height ${2:-1080} --rate 50 \
  --pipeline "appsrc name=src ! queue leaky=downstream max-size-buffers=4 ! videoconvert n-threads=4 ! video/x-raw,format=I420 ! x264enc tune=zerolatency speed-preset=veryfast bitrate=${3:-6000} key-int-max=50 bframes=0 threads=4 ! video/x-h264,profile=constrained-baseline ! rtph264pay name=pay pt=96 config-interval=-1 mtu=1200 aggregate-mode=zero-latency ! udpsink host=127.0.0.1 port=5004 sync=false" \
  > $HOME/encoder.out 2> $HOME/encoder.log < /dev/null &
sleep 2; cat $HOME/encoder.out
