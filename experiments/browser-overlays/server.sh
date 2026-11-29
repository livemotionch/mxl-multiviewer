#!/bin/bash
# server.sh - (re)start serve.py (WebRTC + client page on :8080).
cd "$(dirname "$0")"
pkill -f "python3 serve.py"; sleep 0.5
setsid nohup /usr/bin/python3 serve.py > $HOME/serve.log 2>&1 < /dev/null &
sleep 1; pgrep -f "python3 serve.py" >/dev/null && echo serve-up
