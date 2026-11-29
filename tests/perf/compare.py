#!/usr/bin/env python3
"""Run two multiviewer builds side by side on the bench inputs and compare the same output grains
(both read the same input grains; overlays of label-only tiles are the same). Needs mxl-mv-grab
(tests/tools/grab_grain.cpp) as $MVBENCH_GRAB or on PATH.

compare.py <buildA> <buildB> <layout> <inputs> [format]
"""
import json, os, subprocess, sys, tempfile, time, urllib.request
sys.path.insert(0, os.path.dirname(__file__))
import bench

HOME = os.path.expanduser("~")
SHM = bench.SHM

def start(name, build, port, nmos, seed, outdir, layout, inputs, fmt):
    flows = bench.player_flows()
    state = tempfile.mkdtemp(prefix="cmp-", dir=f"{bench.BENCH}/run")
    os.chmod(state, 0o777)
    routes = [{"input": i, "video": True, "enable": True, "domain_id": bench.player_domain(), "flow_id": flows[i], "sender_id": ""} for i in range(1, inputs + 1)]
    json.dump({"routes": routes}, open(f"{state}/routes.json", "w"))
    env = {"MXL_DOMAIN_SCAN_PATH": SHM, "MV_OUTPUT_DOMAIN_DIR": outdir, "MV_STATE_DIR": "/state", "MXL_CLEANUP_ON_EXIT": "true",
           "MV_BACKEND": "cpu", "MV_OUTPUTS": "1", "MV_OUTPUT_FORMAT": fmt, "MV_OUT1_LAYOUT": layout, "NMOS_ENABLE": "true", "NMOS_DNS_SD": "false",
           "NMOS_HOST_ADDRESS": bench.HOST, "NMOS_REGISTRY_ADDRESS": "127.0.0.1", "NMOS_REGISTRY_PORT": "23210", "NMOS_QUERY_ADDRESS": "127.0.0.1",
           "NMOS_QUERY_PORT": "23210", "NMOS_PORT": str(nmos), "NMOS_SEED": seed, "WEB_PORT": str(port), "TSL_ENABLE": "false", "LOG_LEVEL": "warn",
           "MV_AUDIO_CHANNELS": "0"}
    subprocess.run(["docker", "rm", "-f", name], capture_output=True)
    cmd = ["docker", "run", "-d", "--name", name, "--network", "host", "--user", "1000:1000", "-v", f"{SHM}:{SHM}",
           "-v", f"{state}:/state", "-v", f"{bench.BENCH}:/work:ro"]
    for k, v in env.items():
        cmd += ["-e", f"{k}={v}"]
    cmd += ["--entrypoint", f"/work/{build}/mxl-multiviewer", bench.RUN_IMAGE]
    subprocess.run(cmd, check=True, capture_output=True)

def flow_of(outdir):
    for _ in range(100):
        try:
            for d in os.listdir(outdir):
                if d.endswith(".mxl-flow"):
                    f = json.load(open(f"{outdir}/{d}/flow_def.json"))
                    if f.get("format") == "urn:x-nmos:format:video":
                        return f["id"]
        except OSError:
            pass
        time.sleep(0.2)
    raise SystemExit("no output flow in " + outdir)

def main():
    a, b, layout, inputs = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
    fmt = sys.argv[5] if len(sys.argv) > 5 else "1920x1080p50"
    subprocess.run(["rm", "-rf", f"{SHM}/cmpA", f"{SHM}/cmpB"])
    start("mvcmp-a", a, 28210, 23362, "mvcmp-a", f"{SHM}/cmpA", layout, inputs, fmt)
    start("mvcmp-b", b, 28310, 23462, "mvcmp-b", f"{SHM}/cmpB", layout, inputs, fmt)
    try:
        fa, fb = flow_of(f"{SHM}/cmpA"), flow_of(f"{SHM}/cmpB")
        time.sleep(8)  # warm up: readers running, overlays drawn
        results = []
        for k in range(5):
            index = time.clock_gettime_ns(time.CLOCK_TAI) * 50 // 1_000_000_000 + 25  # half a second ahead (MXL time is CLOCK_TAI)
            outs = []
            for side, d, f in (("a", f"{SHM}/cmpA", fa), ("b", f"{SHM}/cmpB", fb)):
                path = f"/tmp/cmp-{side}.bin"
                outs.append(subprocess.Popen([os.environ.get("MVBENCH_GRAB", "mxl-mv-grab"), d, f, str(index), path], stdout=subprocess.PIPE,
                                             stderr=subprocess.PIPE))
            res = [p.communicate() for p in outs]
            da, db = open("/tmp/cmp-a.bin", "rb").read(), open("/tmp/cmp-b.bin", "rb").read()
            diff = sum(1 for x, y in zip(da, db) if x != y) if da != db else 0
            results.append({"index": index, "bytes": len(da), "differing_bytes": diff, "grab": [r[0].decode().strip() or r[1].decode().strip() for r in res]})
        print(json.dumps({"a": a, "b": b, "layout": layout, "inputs": inputs, "format": fmt, "results": results}))
    finally:
        subprocess.run(["docker", "rm", "-f", "mvcmp-a", "mvcmp-b"], capture_output=True)

if __name__ == "__main__":
    main()
