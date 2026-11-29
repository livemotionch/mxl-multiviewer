#!/usr/bin/env python3
"""One multiviewer bench case (docs/performance.md, lab run 2026-11-29).

Starts mxl-multiviewer (a binary under $MVBENCH/<build>, or a stock image with image:<ref>) in its
own container against a private bench domain ($MVBENCH_DOMAIN, default /dev/shm/mvbench) where an
mxl-test-player writes 16 outputs (player/, labels "Out 1".."Out 16"), with
tests/integration/fake_registry.py on port 23210 for IS-04. Waits --warm seconds, then measures for
--secs: CPU from /proc (the process, and per thread grouped by name: mv-in*, mv-head*, mv-tile*,
mv-ovl*) and the counters from /metrics. Prints one JSON line and appends it to
$MVBENCH/results.jsonl. See tests/perf/README.md.
"""
import argparse, json, os, re, subprocess, sys, tempfile, time, urllib.request

HOME = os.path.expanduser("~")
BENCH = os.environ.get("MVBENCH", f"{HOME}/mvbench")
SHM = os.environ.get("MVBENCH_DOMAIN", "/dev/shm/mvbench")
RUN_IMAGE = os.environ.get("MVBENCH_IMAGE", "mvbench-run:img")  # has the binary's libraries
# NMOS needs a routable address (not loopback): the host's first one by default.
HOST = os.environ.get("MVBENCH_HOST_ADDRESS") or subprocess.run(["hostname", "-I"], capture_output=True, text=True).stdout.split()[0]
WEB = 28110


def player_domain():
    return json.load(open(f"{SHM}/player/domain_def.json"))["id"]
HZ = os.sysconf("SC_CLK_TCK")


def player_flows():
    flows = {}
    base = f"{SHM}/player"
    for d in os.listdir(base):
        try:
            f = json.load(open(f"{base}/{d}/flow_def.json"))
        except Exception:
            continue
        if f.get("format") == "urn:x-nmos:format:video":
            m = re.match(r"Out (\d+)$", f.get("label", ""))
            if m:
                flows[int(m.group(1))] = f["id"]
    return flows


def metrics():
    text = urllib.request.urlopen(f"http://127.0.0.1:{WEB}/metrics", timeout=5).read().decode()
    out = {}
    for line in text.splitlines():
        if not line or line[0] == "#":
            continue
        name, _, value = line.rpartition(" ")
        try:
            out[name] = float(value)
        except ValueError:
            pass
    return out


def cpu(pid):
    """Process ticks and per-thread ticks by name."""
    def ticks(path):
        s = open(path).read()
        fields = s[s.rindex(")") + 2:].split()
        return int(fields[11]) + int(fields[12])
    threads = {}
    for tid in os.listdir(f"/proc/{pid}/task"):
        try:
            name = open(f"/proc/{pid}/task/{tid}/comm").read().strip()
            threads[tid] = (name, ticks(f"/proc/{pid}/task/{tid}/stat"))
        except OSError:
            pass
    return ticks(f"/proc/{pid}/stat"), threads


def group(name):
    return re.sub(r"\d+$", "*", name) if name.startswith("mv-") else "other"


def delta(a, b, key):
    return b.get(key, 0.0) - a.get(key, 0.0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build-base", help="~/mvbench/<build>/mxl-multiviewer, or image:<ref>")
    ap.add_argument("--label", default="")
    ap.add_argument("--inputs", type=int, default=16, help="routed inputs 1..n")
    ap.add_argument("--layouts", default="4x4", help="one layout per head, comma separated")
    ap.add_argument("--format", default="1920x1080p50")
    ap.add_argument("--formats", default="", help="one format per head, comma separated (MV_OUT<h>_FORMAT)")
    ap.add_argument("--preview", default="jpeg", choices=["jpeg", "webrtc", "off"])
    ap.add_argument("--warm", type=float, default=15)
    ap.add_argument("--secs", type=float, default=20)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--perf", default="", help="record perf to this file during the measurement")
    ap.add_argument("--cpus", default="", help="docker --cpuset-cpus")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()

    layouts = a.layouts.split(",")
    heads = len(layouts)
    flows = player_flows()
    os.makedirs(f"{BENCH}/run", exist_ok=True)
    state = tempfile.mkdtemp(prefix="mvstate-", dir=f"{BENCH}/run")
    os.chmod(state, 0o777)
    routes = [{"input": i, "video": True, "enable": True, "domain_id": player_domain(), "flow_id": flows[i], "sender_id": ""}
              for i in range(1, a.inputs + 1)]
    json.dump({"routes": routes}, open(f"{state}/routes.json", "w"))
    env = {
        "MXL_DOMAIN_SCAN_PATH": SHM, "MV_OUTPUT_DOMAIN_DIR": f"{SHM}/mv",
        "MV_STATE_DIR": "/state", "MXL_CLEANUP_ON_EXIT": "true", "MV_BACKEND": "cpu",
        "MV_OUTPUTS": str(heads), "MV_OUTPUT_FORMAT": a.format,
        "NMOS_ENABLE": "true", "NMOS_DNS_SD": "false", "NMOS_HOST_ADDRESS": HOST,
        "NMOS_REGISTRY_ADDRESS": "127.0.0.1", "NMOS_REGISTRY_PORT": "23210",
        "NMOS_QUERY_ADDRESS": "127.0.0.1", "NMOS_QUERY_PORT": "23210", "NMOS_PORT": "23262",
        "NMOS_SEED": "mvbench-mv", "WEB_PORT": str(WEB), "TSL_ENABLE": "false", "LOG_LEVEL": "warn",
        "MV_PREVIEW_MODE": "webrtc" if a.preview == "webrtc" else "jpeg",
    }
    if a.preview == "off":
        env["MV_PREVIEW_FPS"] = "0"
    for h, layout in enumerate(layouts, 1):
        env[f"MV_OUT{h}_LAYOUT"] = layout
    for h, fmt in enumerate([f for f in a.formats.split(",") if f], 1):
        env[f"MV_OUT{h}_FORMAT"] = fmt
    for kv in a.env:
        k, _, v = kv.partition("=")
        env[k] = v
    subprocess.run(["docker", "rm", "-f", "mvbench-mv"], capture_output=True)
    cmd = ["docker", "run", "-d", "--name", "mvbench-mv", "--network", "host", "--user", "1000:1000",
           "-v", f"{SHM}:{SHM}", "-v", f"{state}:/state", "-v", f"{BENCH}:/work:ro"]
    if a.cpus:
        cmd += ["--cpuset-cpus", a.cpus]
    for k, v in env.items():
        cmd += ["-e", f"{k}={v}"]
    if a.build.startswith("image:"):
        cmd += [a.build[6:]]
    else:
        cmd += ["--entrypoint", f"/work/{a.build}/mxl-multiviewer", RUN_IMAGE]
    subprocess.run(cmd, check=True, capture_output=True)
    try:
        pid = int(subprocess.check_output(["docker", "inspect", "-f", "{{.State.Pid}}", "mvbench-mv"]).decode())
        for _ in range(100):
            try:
                metrics()
                break
            except Exception:
                time.sleep(0.2)
        time.sleep(a.warm)
        m0, (p0, t0), w0 = metrics(), cpu(pid), time.time()
        perf = None
        if a.perf:
            perf = subprocess.Popen(["sudo", "perf", "record", "-F", "999", "-g", "--call-graph", "dwarf,16384", "-p", str(pid),
                                     "-o", a.perf, "--", "sleep", str(min(a.secs, 8))],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(a.secs)
        if perf:
            perf.wait()
        m1, (p1, t1), w1 = metrics(), cpu(pid), time.time()
        wall = w1 - w0
        res = {"label": a.label, "build": a.build, "inputs": a.inputs, "layouts": a.layouts, "format": a.formats or a.format,
               "preview": a.preview, "env": a.env, "secs": round(wall, 1),
               "cpu_pct": round(100 * (p1 - p0) / HZ / wall, 1)}
        groups = {}
        for tid, (name, ticks) in t1.items():
            before = t0.get(tid, (name, 0))[1]
            g = group(name)
            groups[g] = groups.get(g, 0) + (ticks - before)
        res["threads_pct"] = {g: round(100 * v / HZ / wall, 1) for g, v in sorted(groups.items()) if v > 0}
        per_head = []
        for h in range(1, heads + 1):
            lab = f'head="{h}"'
            def mk(n):
                return next((k for k in m1 if k.startswith(n + "{") and lab in k), None)
            fr = delta(m0, m1, mk("mxl_multiviewer_output_frames_total") or "")
            late = delta(m0, m1, mk("mxl_multiviewer_output_frames_late_total") or "")
            missed = delta(m0, m1, mk("mxl_multiviewer_output_frames_missed_total") or "")
            ck = next((k for k in m1 if k.startswith("mxl_multiviewer_compose_seconds_sum{") and lab in k), None)
            cc = ck.replace("_sum", "_count") if ck else None
            n = delta(m0, m1, cc) if cc else 0
            mean = delta(m0, m1, ck) / n * 1000 if n else None
            # p95 bucket from the histogram
            buckets = sorted(((float(re.search(r'le="([^"]+)"', k).group(1).replace("+Inf", "inf")), delta(m0, m1, k))
                              for k in m1 if k.startswith("mxl_multiviewer_compose_seconds_bucket{") and lab in k), key=lambda x: x[0])
            p95 = next((le * 1000 for le, c in buckets if n and c >= 0.95 * n), None)
            pk = next((k for k in m1 if k.startswith("mxl_multiviewer_preview_seconds_sum{") and lab in k), None)
            pn = delta(m0, m1, pk.replace("_sum", "_count")) if pk else 0
            per_head.append({"head": h, "frames": int(fr), "expected": round(wall * 50), "late": int(late), "missed": int(missed),
                             "compose_ms": round(mean, 2) if mean is not None else None, "compose_p95_le_ms": p95,
                             "preview_ms": round(delta(m0, m1, pk) / pn * 1000, 2) if pn else None})
        res["heads"] = per_head
        reads = sum(delta(m0, m1, k) for k in m1 if k.startswith("mxl_multiviewer_grains_read_total{"))
        res["grains_read_per_s"] = round(reads / wall, 1)
        print(json.dumps(res))
        with open(f"{BENCH}/results.jsonl", "a") as f:
            f.write(json.dumps(res) + "\n")
    finally:
        if not a.keep:
            subprocess.run(["docker", "rm", "-f", "mvbench-mv"], capture_output=True)


if __name__ == "__main__":
    main()
