#!/bin/bash
# mv.sh <burned|mosaic> [format]  - (re)start the multiviewer (MV_BIN, default ~/mv/build), one head, CPU backend.
MODE=${1:-burned}; FORMAT=${2:-1920x1080p50}
pkill -x mxl-multiviewer; sleep 1
export LD_LIBRARY_PATH=$HOME/mxl-install/lib:$HOME/mxl/build/vcpkg_installed/x64-linux/lib
[ "$MODE" = mosaic ] && export MV_MOSAIC_ONLY=1 || unset MV_MOSAIC_ONLY
MXL_DOMAIN_SCAN_PATH=/dev/shm/mxl MV_OUTPUT_DOMAIN_DIR=/dev/shm/mxl/mv MV_OUTPUT_DOMAIN_ID=cccccccc-cccc-4ccc-8ccc-cccccccccccc \
MV_STATE_DIR=$HOME/mvstate MV_BACKEND=cpu MV_MAX_INPUTS=16 MV_OUTPUTS=1 MV_OUTPUT_FORMAT=$FORMAT \
MV_AUDIO_CHANNELS=0 MV_PREVIEW_FPS=1 NMOS_ENABLE=false TSL_ENABLE=true LOG_FORMAT=text WEB_PORT=8110 \
MV_FEED=${MV_FEED:-1} MV_FEED_METERS=${MV_FEED_METERS:-bin} \
nohup ${MV_BIN:-$HOME/mv/build/mxl-multiviewer} > $HOME/mv.log 2>&1 &
for i in $(seq 50); do curl -sf localhost:8110/livez >/dev/null && break; sleep 0.2; done
echo "started $MODE $FORMAT pid $(pgrep -x mxl-multiviewer)"
