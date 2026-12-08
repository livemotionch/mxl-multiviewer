#!/usr/bin/env bash
# GPU host integration (Livemotion 1.5.1-lm.3, MV_GPU_FLOWS): GPU copies of flows with libmxl-gpu.
#
# On a host with an NVIDIA GPU, Docker and the NVIDIA container runtime; everything runs in
# containers named $PREFIX* (label gfv=1) on its own MXL root $SHM:
#   - mxl-gpu-agent (the AGENT_IMAGE, mxl-gpu v0.1.0) fills the GPU copies of the host flows;
#   - $INPUTS × `mxl-gpu-test host-writer` 1080p50 v210 (every grain one 32-bit tag of its index),
#     a v210a 1080p50 and a 1080i25 flow (mxl-mv-writer);
#   - multiviewer A (MV_GPU_FLOWS=auto) and B (off), CUDA backend, 1080p50 3x3, no overlay.
# Checks: A's progressive inputs come from their GPU copies (the interlaced one from the host), B
# never touches them; A's head is byte for byte B's head for the same indices (mxl-mv-compare);
# A's head GPU copy equals its host grains (`mxl-gpu-test gpu-reader --verify host`); the agent
# killed mid-run: A falls back to the host flows without more late or missed frames than B and the
# heads stay identical; the agent back: A reads the copies again. Prints CPU per process and per
# reader thread and the GPU stage times of both.
#
#   MV_IMAGE=gfv-mv:dev AGENT_IMAGE=gfv-mxl-gpu-agent:0.1.0 tests/integration/gpu_flows.sh
set -euo pipefail

MV_IMAGE="${MV_IMAGE:-mxl-multiviewer:dev}"
AGENT_IMAGE="${AGENT_IMAGE:-mxl-gpu-agent}"
PREFIX="${PREFIX:-gfv-}"
SHM="${SHM:-/dev/shm/gfv}"
CFG="${CFG:-$HOME/gfv/cfg}"
DOCKER="${DOCKER:-sudo docker}"
INPUTS="${INPUTS:-6}"
PORT_A="${PORT_A:-18210}"
PORT_B="${PORT_B:-18211}"
MEASURE_S="${MEASURE_S:-20}"

GPU=(--runtime nvidia --gpus all -e NVIDIA_DRIVER_CAPABILITIES=compute,video,utility)
RUN=(--label gfv=1 --user 1000:1000 -v "$SHM:/mxg")

cleanup() {
  local ids
  ids="$($DOCKER ps -aq --filter label=gfv=1 --filter "name=^${PREFIX}")"
  if [[ -n "$ids" ]]; then $DOCKER rm -f $ids >/dev/null 2>&1 || true; fi
  sudo rm -rf "$SHM" "$CFG"
}
trap cleanup EXIT
cleanup

sudo install -d -o 1000 -g 1000 -m 2775 "$SHM" "$SHM/src"
sudo install -d -o 1000 -g 1000 -m 2775 "$CFG" "$CFG/a" "$CFG/b"
DOMAIN_ID="9a1f0000-0000-4000-8000-0000000000aa"
echo "{\"id\":\"$DOMAIN_ID\",\"label\":\"gfv-src\"}" | sudo -u '#1000' tee "$SHM/src/domain_def.json" >/dev/null
echo '{"urn:x-mxl:option:history_duration/v1.0":200000000}' | sudo -u '#1000' tee "$SHM/src/options.json" >/dev/null

flow() { printf '9a1f%04x-0000-4000-8000-%012x' "$1" "$1"; }
KEYED="$(flow 100)"
INTERLACED="$(flow 101)"
python3 - "$DOMAIN_ID" "$INPUTS" "$KEYED" "$INTERLACED" <<'PY' | sudo -u '#1000' tee "$CFG/a/routes.json" "$CFG/b/routes.json" >/dev/null
import json, sys
domain, n, keyed, interlaced = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
flows = ["9a1f%04x-0000-4000-8000-%012x" % (i, i) for i in range(1, n + 1)] + [keyed, interlaced]
print(json.dumps({"routes": [{"input": i + 1, "video": True, "enable": True, "domain_id": domain, "flow_id": f, "sender_id": ""} for i, f in enumerate(flows)]}))
PY

echo "== agent, writers"
$DOCKER run -d --name "${PREFIX}agent" "${RUN[@]}" --runtime nvidia --gpus all "$AGENT_IMAGE" --domain /mxg/src --stats-s 5 >/dev/null
WRITERS=""
for i in $(seq 1 "$INPUTS"); do
  WRITERS+="/opt/mxl-gpu/bin/mxl-gpu-test host-writer --domain /mxg/src --flow $(flow "$i") --name w$i --width 1920 --height 1080 --rate 50 >/dev/null & "
done
$DOCKER run -d --name "${PREFIX}writers" "${RUN[@]}" --entrypoint sh "$AGENT_IMAGE" -c "${WRITERS} wait" >/dev/null
$DOCKER run -d --name "${PREFIX}writers2" "${RUN[@]}" --entrypoint sh "$MV_IMAGE" -c \
  "umask 0002;
   mxl-mv-writer --domain /mxg/src --flow $KEYED --width 1920 --height 1080 --rate 50 --y 700 --key 512 &
   mxl-mv-writer --domain /mxg/src --flow $INTERLACED --width 1920 --height 1080 --rate 25 --y 300 --y2 800 --interlace tff &
   wait" >/dev/null

start_mv() { # name port mode
  $DOCKER run -d --name "${PREFIX}mv-$1" "${RUN[@]}" "${GPU[@]}" -v "$CFG/$1:/config" -p "127.0.0.1:$2:8110" \
    -e MXL_DOMAIN_SCAN_PATH=/mxg -e MV_OUTPUT_DOMAIN_DIR="/mxg/mv-$1" -e MV_BACKEND=cuda -e MV_GPU_FLOWS="$3" \
    -e MV_MAX_INPUTS=$((INPUTS + 2)) -e MV_ACTIVE_LAYOUT=3x3 -e MV_OVERLAY=none -e MV_PREVIEW_FPS=0 -e MV_AUDIO_CHANNELS=0 \
    -e NMOS_ENABLE=false -e TSL_ENABLE=false -e NMOS_SEED="gfv-$1" -e LOG_LEVEL=info "$MV_IMAGE" >/dev/null
}
echo "== multiviewer A (MV_GPU_FLOWS=auto) and B (off)"
start_mv a "$PORT_A" auto
start_mv b "$PORT_B" off

api() { curl -sf "http://127.0.0.1:$1$2"; }
for _ in $(seq 1 100); do
  api "$PORT_A" /livez >/dev/null 2>&1 && api "$PORT_B" /livez >/dev/null 2>&1 && break
  sleep 0.3
done
api "$PORT_A" /api/v1/info | python3 -c 'import json,sys; i=json.load(sys.stdin); print("A:", i["version"], "gpu_flows", i["gpu_flows"], "active", i["gpu_flows_active"]); assert i["gpu_flows_active"]'
api "$PORT_B" /api/v1/info | python3 -c 'import json,sys; i=json.load(sys.stdin); print("B:", i["version"], "gpu_flows", i["gpu_flows"], "active", i["gpu_flows_active"]); assert not i["gpu_flows_active"]'
HEAD_A="$(api "$PORT_A" /api/v1/outputs | python3 -c 'import json,sys; print(json.load(sys.stdin)["outputs"][0]["video_flow_id"])')"
HEAD_B="$(api "$PORT_B" /api/v1/outputs | python3 -c 'import json,sys; print(json.load(sys.stdin)["outputs"][0]["video_flow_id"])')"
echo "heads: A $HEAD_A, B $HEAD_B"

inputs() { # port: input gpu_copy gpu_copy_frames host_frames
  api "$1" /api/v1/inputs | python3 -c '
import json, sys
for i in json.load(sys.stdin)["inputs"]:
    v = i["video"]
    print(i["index"], v["state"], v["gpu_copy"], v["gpu_copy_frames"], v["host_frames"])'
}
metric() { # port name-with-labels-regex: the sum of the matching samples
  api "$1" /metrics | python3 -c '
import re, sys
pat = re.compile(sys.argv[1])
print(int(sum(float(l.rsplit(" ", 1)[1]) for l in sys.stdin if not l.startswith("#") and pat.search(l.rsplit(" ", 1)[0]))))' "$2"
}
missed_late() { echo "$(metric "$1" 'output_frames_missed_total')/$(metric "$1" 'output_frames_late_total')/$(metric "$1" 'input_late_grains_total')"; }

# The copies come up within a second or two (the agent starts filling on demand).
ok=0
for _ in $(seq 1 40); do
  sleep 0.5
  reading="$(inputs "$PORT_A" | awk -v n="$INPUTS" '$1 <= n + 1 && $3 == "reading" { c++ } END { print c + 0 }')"
  [[ "$reading" == $((INPUTS + 1)) ]] && { ok=1; break; }
done
echo "== inputs A (index state gpu_copy gpu_copy_frames host_frames)"; inputs "$PORT_A"
echo "== inputs B"; inputs "$PORT_B"
[[ "$ok" == 1 ]] || { echo "A's progressive inputs do not read their GPU copies" >&2; $DOCKER logs --tail 40 "${PREFIX}mv-a" >&2; exit 1; }
inputs "$PORT_A" | awk -v n="$INPUTS" '$1 == n + 2 && $3 != "off" { exit 1 }' || { echo "the interlaced input must stay on the host path" >&2; exit 1; }
inputs "$PORT_B" | awk '$3 != "off" || $4 != 0 { exit 1 }' || { echo "B (off) touched a GPU copy" >&2; exit 1; }

compare() { # seconds: the summary line (the per-second lines with a difference or a gap to stderr)
  $DOCKER run --rm --name "${PREFIX}compare" "${RUN[@]}" --entrypoint mxl-mv-compare "$MV_IMAGE" /mxg/mv-a "$HEAD_A" /mxg/mv-b "$HEAD_B" "$1" |
    awk '/summary/ { print; next } !/"different":0,"missing":0/ { print "  second " NR ": " $0 > "/dev/stderr" }'
}
cpu() { # container: CPU seconds (cgroup), and per thread group (mv-in, mv-head, …)
  $DOCKER exec "$1" sh -c 'cat /sys/fs/cgroup/cpu.stat; for t in /proc/1/task/*; do echo "T $(cat $t/comm) $(cut -d" " -f14,15 $t/stat)"; done'
}
cpu_delta() { # before after seconds label
  python3 - "$1" "$2" "$3" "$4" <<'PY'
import re, sys
def parse(text):
    usage, threads = 0, {}
    for line in text.splitlines():
        if line.startswith("usage_usec"):
            usage = int(line.split()[1]) / 1e6
        elif line.startswith("T "):
            _, name, ut, st = line.split()
            group = re.sub(r"\d+$", "", name)
            threads[group] = threads.get(group, 0) + (int(ut) + int(st)) / 100.0
    return usage, threads
(u0, t0), (u1, t1), secs = parse(open(sys.argv[1]).read()), parse(open(sys.argv[2]).read()), float(sys.argv[3])
groups = {g: (t1.get(g, 0) - t0.get(g, 0)) / secs * 100 for g in t1}
top = ", ".join(f"{g} {v:.1f}%" for g, v in sorted(groups.items(), key=lambda x: -x[1])[:5])
print(f"{sys.argv[4]}: {(u1 - u0) / secs * 100:.1f}% of a core ({top})")
PY
}
gpu_stages() { # port
  api "$1" /metrics | python3 -c '
import re, sys
s, c = {}, {}
for l in sys.stdin:
    m = re.match(r"mxl_multiviewer_compose_gpu_seconds_(sum|count)\{.*stage=\"(\w+)\".*\} (\S+)", l)
    if m:
        (s if m.group(1) == "sum" else c)[m.group(2)] = float(m.group(3))
print(" ".join(f"{k} {s[k] / c[k] * 1000:.3f}ms" for k in s if c.get(k)))'
}

echo "== heads A and B, grain by grain (${MEASURE_S} s), CPU meanwhile"
TMP="$(mktemp -d)"
cpu "${PREFIX}mv-a" >"$TMP/a0"; cpu "${PREFIX}mv-b" >"$TMP/b0"; cpu "${PREFIX}agent" >"$TMP/g0"
BEFORE_A="$(missed_late "$PORT_A")"; BEFORE_B="$(missed_late "$PORT_B")"
RESULT="$(compare "$MEASURE_S")" || true
cpu "${PREFIX}mv-a" >"$TMP/a1"; cpu "${PREFIX}mv-b" >"$TMP/b1"; cpu "${PREFIX}agent" >"$TMP/g1"
echo "compare: $RESULT"
echo "missed/late/input-late A: $BEFORE_A -> $(missed_late "$PORT_A"), B: $BEFORE_B -> $(missed_late "$PORT_B")"
cpu_delta "$TMP/a0" "$TMP/a1" "$MEASURE_S" "CPU A (gpu flows)"
cpu_delta "$TMP/b0" "$TMP/b1" "$MEASURE_S" "CPU B (off)"
cpu_delta "$TMP/g0" "$TMP/g1" "$MEASURE_S" "CPU agent"
echo "GPU per frame A: $(gpu_stages "$PORT_A")"
echo "GPU per frame B: $(gpu_stages "$PORT_B")"
echo "input frames A: gpu_copy $(metric "$PORT_A" 'input_frames_total\{.*source="gpu_copy"'), host $(metric "$PORT_A" 'input_frames_total\{.*source="host"')"
echo "fallbacks A: $(api "$PORT_A" /metrics | grep gpu_copy_fallbacks_total | sed 's/mxl_multiviewer_gpu_copy_fallbacks_total//' | tr '\n' ' ')"
echo "agent: $($DOCKER logs --tail 2 "${PREFIX}agent" 2>&1 | tail -1 | cut -c1-400)"
echo "$RESULT" | python3 -c 'import json,sys; r=json.loads(sys.stdin.read()); assert r["different"] == 0 and r["same"] > 0, r' ||
  { echo "A's head differs from B's" >&2; exit 1; }

echo "== A's head GPU copy against its host grains (10 s)"
HV="$($DOCKER run --rm --name "${PREFIX}hv" "${RUN[@]}" --runtime nvidia --gpus all --entrypoint timeout "$AGENT_IMAGE" 10 \
  /opt/mxl-gpu/bin/mxl-gpu-test gpu-reader --domain /mxg/mv-a --flow "$HEAD_A" --verify host --fallback off || true)"
echo "$HV" | python3 -c '
import json, sys
t = {}
for l in sys.stdin:
    try: j = json.loads(l)
    except Exception: continue
    for k in ("dev_ok", "host_same", "host_diff", "host_none", "overrun", "too_late", "missed", "corrupt"):
        t[k] = t.get(k, 0) + j.get(k, 0)
print("head copy:", t)
assert t.get("host_same", 0) > 0 and t.get("host_diff", 0) == 0 and t.get("corrupt", 0) == 0, t'
GRAINS="$(api "$PORT_A" /api/v1/outputs | python3 -c 'import json,sys; o=json.load(sys.stdin)["outputs"][0]; print(o["gpu_copy"], o["gpu_copy_grains"], o["frames"])')"
echo "A head: gpu_copy grains frames = $GRAINS"

echo "== agent killed mid-run (${MEASURE_S} s)"
BEFORE_A="$(missed_late "$PORT_A")"; BEFORE_B="$(missed_late "$PORT_B")"
(sleep 5; $DOCKER kill "${PREFIX}agent" >/dev/null; echo "agent killed") &
RESULT="$(compare "$MEASURE_S")" || true
wait
AFTER_A="$(missed_late "$PORT_A")"; AFTER_B="$(missed_late "$PORT_B")"
echo "compare: $RESULT"
echo "missed/late/input-late A: $BEFORE_A -> $AFTER_A, B: $BEFORE_B -> $AFTER_B"
echo "copy waits A (all inputs, whole run): $(api "$PORT_A" /metrics | python3 -c '
import re, sys
b = {}
for l in sys.stdin:
    m = re.match(r"mxl_multiviewer_gpu_copy_wait_seconds_bucket\{.*le=\"([^\"]+)\".*\} (\S+)", l)
    if m:
        b[m.group(1)] = b.get(m.group(1), 0) + float(m.group(2))
print(" ".join(f"le {k}s: {int(v)}" for k, v in b.items()))')"
echo "fallbacks A: $(api "$PORT_A" /metrics | grep gpu_copy_fallbacks_total | sed 's/mxl_multiviewer_gpu_copy_fallbacks_total//' | tr '\n' ' ')"
echo "== inputs A"; inputs "$PORT_A"
inputs "$PORT_A" | awk -v n="$INPUTS" '$1 <= n + 1 && $3 != "waiting" { exit 1 }' || { echo "A's inputs must wait for their copies without the agent" >&2; exit 1; }
echo "$RESULT" | python3 -c 'import json,sys; r=json.loads(sys.stdin.read()); assert r["different"] == 0 and r["same"] > 0, r' ||
  { echo "A's head differs from B's around the agent's death" >&2; exit 1; }
python3 - "$BEFORE_A" "$AFTER_A" "$BEFORE_B" "$AFTER_B" <<'PY' || { echo "A missed or was late more than B after the agent died" >&2; exit 1; }
import sys
d = lambda a, b: [y - x for x, y in zip(map(int, a.split("/")), map(int, b.split("/")))]
a, b = d(sys.argv[1], sys.argv[2]), d(sys.argv[3], sys.argv[4])
print("deltas missed/late/input-late A", a, "B", b)
assert a[0] <= b[0] + 1 and a[1] <= b[1] + 1 and a[2] <= b[2] + 2, (a, b)
PY

echo "== agent back"
$DOCKER rm -f "${PREFIX}agent" >/dev/null
$DOCKER run -d --name "${PREFIX}agent" "${RUN[@]}" --runtime nvidia --gpus all "$AGENT_IMAGE" --domain /mxg/src --stats-s 5 >/dev/null
ok=0
F0="$(metric "$PORT_A" 'input_frames_total\{.*source="gpu_copy"')"
for _ in $(seq 1 30); do
  sleep 0.5
  reading="$(inputs "$PORT_A" | awk -v n="$INPUTS" '$1 <= n + 1 && $3 == "reading" { c++ } END { print c + 0 }')"
  [[ "$reading" == $((INPUTS + 1)) && "$(metric "$PORT_A" 'input_frames_total\{.*source="gpu_copy"')" -gt "$F0" ]] && { ok=1; break; }
done
echo "== inputs A"; inputs "$PORT_A"
echo "imports A: $(metric "$PORT_A" 'gpu_copy_imports_total')"
[[ "$ok" == 1 ]] || { echo "A did not read the GPU copies again" >&2; exit 1; }
RESULT="$(compare 5)" || true
echo "compare: $RESULT"
echo "$RESULT" | python3 -c 'import json,sys; r=json.loads(sys.stdin.read()); assert r["different"] == 0 and r["same"] > 0, r'
echo "== layout 2x2: only the inputs it shows keep their copies' demand"
for port in "$PORT_A" "$PORT_B"; do curl -sf -X POST "http://127.0.0.1:$port/api/v1/layouts/2x2/activate" >/dev/null; done
ok=0
for _ in $(seq 1 20); do
  sleep 0.5
  inputs "$PORT_A" | awk -v n="$INPUTS" '($1 <= 4 && $3 != "reading") || ($1 > 4 && $3 != "off") { exit 1 }' && { ok=1; break; }
done
echo "== inputs A"; inputs "$PORT_A"
[[ "$ok" == 1 ]] || { echo "unshown inputs must drop their copies" >&2; exit 1; }
RESULT="$(compare 5)" || true
echo "compare: $RESULT"
echo "$RESULT" | python3 -c 'import json,sys; r=json.loads(sys.stdin.read()); assert r["different"] == 0 and r["same"] > 0, r'
rm -rf "$TMP"
echo "gpu_flows: OK"
