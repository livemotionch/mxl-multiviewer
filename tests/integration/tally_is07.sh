#!/usr/bin/env bash
# IS-07 tally (Livemotion, SPECIFICATION.md §4.4 and §7): input 1's tally receivers as the stack's
# orchestrator connects them. The receivers' IS-04 and IS-05 resources are the contract's; an IS-05
# activation subscribes to a fake IS-07 WebSocket source (fake_is07_source.py); Program puts the
# right lamp red and Preview the left lamp green on the output and into GET /api/v1/inputs; TSL and
# PUT /api/v1/tally are ignored for the input meanwhile; the source going away (closed, or silent
# for 12 s) turns the lamps off with TALLY LOST, and its return brings the state back; deactivation
# gives the input back to TSL/PUT.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="${1:-$ROOT/build/mxl-multiviewer}"
WRITER="${2:-$ROOT/build/mxl-mv-writer}"
SAMPLE="${3:-$ROOT/build/mxl-mv-sample}"
LIB_DIR="${MXL_LIB_DIR:-/tmp/mxl-install/lib}"
WEB_PORT="${MV_TEST_WEB_PORT:-18140}"
NMOS_PORT=13362
REG_PORT=13310
WS_PORT=17105
CTL_PORT=17106
TSL_PORT=18920

if [[ ! -x "$BIN" || ! -x "$WRITER" || ! -x "$SAMPLE" ]]; then
  echo "missing binaries (pass mxl-multiviewer mxl-mv-writer mxl-mv-sample)" >&2
  exit 1
fi

WORK="$(mktemp -d /dev/shm/mv-tally-XXXXXX)"
PIDS=()
cleanup() {
  if [[ -n "${MV_PID:-}" ]]; then kill "$MV_PID" 2>/dev/null || true; wait "$MV_PID" 2>/dev/null || true; fi
  for pid in "${PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
  rm -rf "$WORK"
}
trap cleanup EXIT

DOMAIN_ID="eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee"
FLOW_ID="e0000001-0000-4000-8000-000000000001"
SRC_PGM="5a000001-0000-4000-8000-000000000001"
SRC_PVW="5a000002-0000-4000-8000-000000000002"
SND_PGM="5e000001-0000-4000-8000-000000000001"
SND_PVW="5e000002-0000-4000-8000-000000000002"

mkdir -p "$WORK/src" "$WORK/config"
echo "{\"id\":\"$DOMAIN_ID\",\"label\":\"src\"}" > "$WORK/src/domain_def.json"
echo '{"urn:x-mxl:option:history_duration/v1.0":200000000}' > "$WORK/src/options.json"
echo "{\"routes\":[{\"input\":1,\"video\":true,\"enable\":true,\"domain_id\":\"$DOMAIN_ID\",\"flow_id\":\"$FLOW_ID\",\"sender_id\":\"\"}]}" > "$WORK/config/routes.json"

python3 "$ROOT/tests/integration/fake_registry.py" "$REG_PORT" >"$WORK/registry.log" 2>&1 &
PIDS+=($!)
python3 "$ROOT/tests/integration/fake_is07_source.py" "$WS_PORT" "$CTL_PORT" >"$WORK/is07.log" 2>&1 &
PIDS+=($!)

export LD_LIBRARY_PATH="${LIB_DIR}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
"$WRITER" --domain "$WORK/src" --flow "$FLOW_ID" --width 192 --height 108 --rate 50 --y 200 >"$WORK/w1.log" 2>&1 &
PIDS+=($!)

MXL_DOMAIN_SCAN_PATH="$WORK" \
MV_OUTPUT_DOMAIN_DIR="$WORK/mv" \
MV_STATE_DIR="$WORK/config" \
MXL_CLEANUP_ON_EXIT=true \
MV_BACKEND=cpu \
MV_MAX_INPUTS=2 \
MV_OUTPUT_FORMAT=192x108p50 \
MV_AUDIO_CHANNELS=0 \
TSL_ENABLE=true \
TSL_UDP_PORT="$TSL_PORT" \
TSL_TCP_PORT="$((TSL_PORT + 1))" \
NMOS_ENABLE=true \
NMOS_REGISTRY_ADDRESS=127.0.0.1 \
NMOS_REGISTRY_PORT="$REG_PORT" \
NMOS_PORT="$NMOS_PORT" \
NMOS_SEED=tally-seed \
WEB_PORT="$WEB_PORT" \
LOG_LEVEL=info \
"$BIN" >"$WORK/mv.log" 2>&1 &
MV_PID=$!

api() { curl -sf "http://127.0.0.1:${WEB_PORT}$1"; }
ctl() { curl -sf -X POST "http://127.0.0.1:${CTL_PORT}$1" >/dev/null; }
fail() {
  echo "$1" >&2
  echo "--- multiviewer log" >&2
  grep -E 'tally|nmos|error' "$WORK/mv.log" | tail -40 >&2 || true
  echo "--- inputs" >&2
  api /api/v1/inputs | python3 -c 'import json,sys; [print(i["index"], i["tally_state"], i["tsl_lh"], i["tsl_rh"]) for i in json.load(sys.stdin)["inputs"]]' >&2 || true
  echo "--- fake source" >&2
  curl -sf "http://127.0.0.1:${CTL_PORT}/log" >&2 || true
  exit 1
}
alive() {
  if ! kill -0 "$MV_PID" 2>/dev/null; then
    wait "$MV_PID" && code=0 || code=$?
    echo "multiviewer exited ($code)" >&2
    tail -40 "$WORK/mv.log" >&2
    exit 1
  fi
}
for _ in $(seq 1 100); do
  alive
  api /livez >/dev/null 2>&1 && curl -sf "http://127.0.0.1:${NMOS_PORT}/x-nmos/node/v1.3/receivers" >/dev/null 2>&1 && break
  sleep 0.2
done

# The receivers as the contract has them (lm-mxl-stack docs/tally-is07.md §4.2.1).
read -r PGM PVW < <(api /api/v1/info | python3 -c 'import json,sys; r=json.load(sys.stdin)["receivers"][0]; print(r["tally_program"], r["tally_preview"])')
NODE="http://127.0.0.1:${NMOS_PORT}/x-nmos"
python3 - "$(curl -sf "$NODE/node/v1.3/receivers/$PGM")" "$(curl -sf "$NODE/node/v1.3/receivers/$PVW")" \
  "$(curl -sf "$NODE/connection/v1.1/single/receivers/$PGM/constraints")" "$(curl -sf "$NODE/node/v1.3/devices")" "$PGM" "$PVW" <<'PY' || fail "tally receiver resources differ from the contract"
import json, sys
pgm, pvw, constraints, devices = (json.loads(a) for a in sys.argv[1:5])
ids = sys.argv[5:7]
for r, label in ((pgm, "MV In 1 Tally Program"), (pvw, "MV In 1 Tally Preview")):
    assert r["label"] == label, r["label"]
    assert r["format"] == "urn:x-nmos:format:data", r["format"]
    assert r["transport"] == "urn:x-nmos:transport:websocket", r["transport"]
    assert r["caps"]["media_types"] == ["application/json"], r["caps"]
    assert r["caps"]["event_types"] == ["boolean"], r["caps"]
    assert r["interface_bindings"] == [], r["interface_bindings"]
    assert r["tags"] == {}, r["tags"]
    assert r["subscription"] == {"sender_id": None, "active": False}, r["subscription"]
assert constraints == [{"connection_uri": {}, "connection_authorization": {}, "ext_is_07_source_id": {}, "ext_is_07_rest_api_url": {}}], constraints
assert all(i in devices[0]["receivers"] for i in ids), devices[0]["receivers"]
print("receivers:", pgm["label"], "/", pvw["label"])
PY

# One full-frame tile of input 1 with the caption band (16 px from y=92) and lamps (8 px at y=96):
# LH at x 4..11, RH at x 180..187. TALLY LOST: an amber box above the band, around x 60..132, y 74..88.
curl -sf -X PUT -H 'Content-Type: application/json' \
  -d '{"version":1,"name":"tally","tiles":[{"id":"a","input":1,"alarm_labels":false,"alarm_border":false,"format_label":false,"audio_bars":false,"rect":{"x":0,"y":0,"w":1,"h":1}}]}' \
  "http://127.0.0.1:${WEB_PORT}/api/v1/layouts/tally" >/dev/null
curl -sf -X POST "http://127.0.0.1:${WEB_PORT}/api/v1/layouts/tally/activate" >/dev/null
FLOW_OUT="$(api /api/v1/outputs | python3 -c 'import json,sys; print(json.load(sys.stdin)["outputs"][0]["video_flow_id"])')"
sample() { "$SAMPLE" --domain "$WORK/mv" --flow "$FLOW_OUT" --x "$1" --y "$2" --width 192; }
near() { (( $1 >= $2 - 8 && $1 <= $2 + 8 )); }
# 10-bit Y: red 367, green 485; an off lamp shows the band (< 150).
state() { api /api/v1/inputs | python3 -c 'import json,sys; t=json.load(sys.stdin)["inputs"][0]["tally_state"]; print("%s %s %s %s" % (str(t["program"]).lower(), str(t["preview"]).lower(), t["link"], t["path"]))'; }
wait_for() { # $1 expected "program preview link path", $2 lh expectation (red|green|off), $3 rh, $4 seconds
  local want="$1" lh="$2" rh="$3" tries=$(( ${4:-5} * 5 ))
  for _ in $(seq 1 "$tries"); do
    alive
    local got lhv rhv
    got="$(state)"; lhv="$(sample 7 99)"; rhv="$(sample 183 99)"
    if [[ "$got" == "$want" ]] && lamp "$lhv" "$lh" && lamp "$rhv" "$rh"; then
      echo "ok: $got lh=$lhv rh=$rhv"
      return 0
    fi
    sleep 0.2
  done
  fail "expected '$want' lh=$lh rh=$rh, got '$got' lh=$lhv rh=$rhv"
}
lamp() { case "$2" in red) near "$1" 367 ;; green) near "$1" 485 ;; off) (( $1 < 150 )) ;; esac; }
lost_caption() { local y; y="$(sample 66 80)"; (( y > 450 )); }

send_tsl() { # input 1 (display 0): RH red, LH green (as the stack sends Program and Preview)
  python3 - "$TSL_PORT" <<'PY'
import socket, struct, sys
text = b"TSL"
display = struct.pack("<HHH", 0, 1 | (2 << 4), len(text)) + text
body = struct.pack("<BBH", 0, 0x00, 0) + display
socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(struct.pack("<H", len(body)) + body, ("127.0.0.1", int(sys.argv[1])))
PY
}

# Before IS-07: TSL drives the lamps (path tsl).
for _ in 1 2 3; do send_tsl; sleep 0.1; done
wait_for "true true none tsl" green red

patch() { # receiver, sender, source, enable
  local params
  if [[ "$4" == true ]]; then
    params="[{\"connection_uri\":\"ws://127.0.0.1:${WS_PORT}/x-nmos/events/ws\",\"connection_authorization\":false,\"ext_is_07_source_id\":\"$3\",\"ext_is_07_rest_api_url\":\"http://127.0.0.1:${WS_PORT}/x-nmos/events/v1.0/sources/$3/\"}]"
    curl -sf -X PATCH -H 'Content-Type: application/json' \
      -d "{\"sender_id\":\"$2\",\"master_enable\":true,\"activation\":{\"mode\":\"activate_immediate\"},\"transport_params\":$params}" \
      "$NODE/connection/v1.1/single/receivers/$1/staged" >/dev/null || fail "IS-05 PATCH refused"
  else
    curl -sf -X PATCH -H 'Content-Type: application/json' \
      -d '{"sender_id":null,"master_enable":false,"activation":{"mode":"activate_immediate"}}' \
      "$NODE/connection/v1.1/single/receivers/$1/staged" >/dev/null || fail "IS-05 PATCH refused"
  fi
}

# The source's state before anyone subscribes: Program on, Preview off (late join).
ctl "/state?source=$SRC_PGM&value=true"
ctl "/state?source=$SRC_PVW&value=false"
patch "$PGM" "$SND_PGM" "$SRC_PGM" true
patch "$PVW" "$SND_PVW" "$SRC_PVW" true
wait_for "true false ok is07" off red
curl -sf "http://127.0.0.1:${CTL_PORT}/log" | python3 -c "import json,sys; s=json.load(sys.stdin)['subscriptions'][-1]; assert sorted(s)==sorted(['$SRC_PGM','$SRC_PVW']), s" \
  || fail "the subscription command does not list both sources"
curl -sf "$NODE/node/v1.3/receivers/$PGM" | python3 -c "import json,sys; s=json.load(sys.stdin)['subscription']; assert s=={'sender_id':'$SND_PGM','active':True}, s" \
  || fail "IS-04 subscription not updated"

# TSL and PUT /api/v1/tally are ignored for the input now.
for _ in 1 2 3; do send_tsl; sleep 0.1; done
IGNORED="$(curl -sf -X PUT -H 'Content-Type: application/json' -d '{"inputs":[{"input":1,"lh":1,"rh":2},{"input":2,"rh":1}]}' "http://127.0.0.1:${WEB_PORT}/api/v1/tally")"
python3 -c 'import json,sys; assert json.loads(sys.argv[1])["ignored"] == [1], sys.argv[1]' "$IGNORED" || fail "PUT /api/v1/tally not ignored: $IGNORED"
wait_for "true false ok is07" off red

# Preview on, Program off.
ctl "/state?source=$SRC_PVW&value=true"
wait_for "true true ok is07" green red
ctl "/state?source=$SRC_PGM&value=false"
wait_for "false true ok is07" green off

# The source closes: lost at once, lamps off, TALLY LOST; back with the state when it listens again.
ctl "/state?source=$SRC_PGM&value=true"
wait_for "true true ok is07" green red
ctl /stop
wait_for "false false lost is07" off off 4
lost_caption || fail "no TALLY LOST caption on the tile ($(sample 66 80))"
echo "TALLY LOST caption: Y=$(sample 66 80)"
ctl /start
wait_for "true true ok is07" green red 15
lost_caption && fail "TALLY LOST caption stays after the link is back"

# Silent for 12 s (connection open, no messages, no health answers): lost; back when it talks again.
ctl /mute
sleep 10
[[ "$(state)" == "true true ok is07" ]] || fail "lost before 12 s of silence: $(state)"
wait_for "false false lost is07" off off 6
ctl /unmute
wait_for "true true ok is07" green red 15

# The latency metric.
api /metrics | grep -q '^mxl_multiviewer_tally_latency_seconds_count{input="1"} ' || fail "no tally_latency_seconds on /metrics"

# Deactivated: off, link none; TSL drives the input again.
patch "$PGM" "" "" false
patch "$PVW" "" "" false
wait_for "false false none none" off off
for _ in 1 2 3; do send_tsl; sleep 0.1; done
wait_for "true true none tsl" green red

echo "IS-07 tally: ok"
