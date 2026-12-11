#!/usr/bin/env python3
"""An update without interruption, end to end (Livemotion; src/app/handover.hpp,
lm-mxl-stack docs/function-handover.md).

Multiviewer A runs two heads (head 1 with its overlay burned in, head 2 mosaic-only) of two
`mxl-mv-writer --moving 50` inputs, its IS-07 tally receivers connected to a fake IS-07 source,
registered in a fake registry. Multiviewer B starts as a standby on the same output domain,
seed and state folder (as the orchestrator starts the new version, with ports of its own).
A's layout, tally, routes and overlay mode change after B started, so B only has them from
the snapshot. B takes over A's state and A's flows at a grain, A stops, B registers.
`mxl-mv-sums` reads every grain of both heads meanwhile: none may be missing or invalid, and
since the inputs repeat every 50 grains, B's first 100 grains of each head are the pictures A
drew 50 grains before.

    LD_LIBRARY_PATH=/opt/mxl/lib python3 tests/integration/handover.py build [/tmp/mv-handover]

`build` holds mxl-multiviewer, mxl-mv-writer and mxl-mv-sums (built with MV_WITH_NMOS).
Exit status 0 when every check passes.

E2E_HEAD1_FORMAT=960x540p50: A's head 1 runs in that format (changed at run time, as on the dev
VM) when B starts, so A writes another head 1 flow than B's configuration names: B must still be
a standby (presence lock; a version without it: any flow written in the output domain), take
A's formats from the snapshot and write A's flows. A rate other than 50 (640x360p25) checks
the grains split by the handover's index on a head at another rate.
E2E_OLD_BIN=dir: A is the mxl-multiviewer in dir (an older version, e.g. 1.5.1-lm.4 without
the presence lock, or 1.5.1-lm.5 with its own TSL receiver); B is BIN's.

TSL (gone in 1.5.1-lm.6): both get TSL_* ports in their environment (an older A listens there, a
newer one ignores them); head 1 shows a tile with `umd_source: tsl` (loads as fixed text, the same
caption either way); input 3 (on no head) gets TSL tally on A, and a snapshot without it (A without
TSL) gets such an entry as 1.5.1-lm.5 writes it: B loads it without a warning and ignores it.
"""
import json
import math
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = sys.argv[1] if len(sys.argv) > 1 else "build"
ROOT = sys.argv[2] if len(sys.argv) > 2 else "/tmp/mv-handover"
PORTS = {"a": {"web": 18301, "nmos": 13401, "tsl": 18911}, "b": {"web": 18302, "nmos": 13403, "tsl": 18913}}
REG = 13310
WS, CTL = 17205, 17206
DOMAIN = "eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee"
FLOWS = ["e0000001-0000-4000-8000-000000000001", "e0000002-0000-4000-8000-000000000002"]
SRC_PGM = "5a000001-0000-4000-8000-000000000001"
SRC_PVW = "5a000002-0000-4000-8000-000000000002"
SND_PGM = "5e000001-0000-4000-8000-000000000001"
SND_PVW = "5e000002-0000-4000-8000-000000000002"
procs, failures = [], []


def host_address():
    """The first non-loopback IPv4 (NMOS_HOST_ADDRESS may not be loopback)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))
        return s.getsockname()[0]
    finally:
        s.close()


def call(method, url, body=None, ok=(200,)):
    data = None if body is None else (body if isinstance(body, bytes) else json.dumps(body).encode())
    req = urllib.request.Request(url, data, {"content-type": "application/json"}, method=method)
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            raw = r.read()
            return r.status, (json.loads(raw) if raw[:1] in (b"{", b"[") else raw.decode()), dict(r.headers)
    except urllib.error.HTTPError as e:
        raw = e.read().decode()
        if e.code in ok:
            return e.code, (json.loads(raw) if raw[:1] in ("{", "[") else raw), dict(e.headers)
        raise RuntimeError(f"{method} {url}: {e.code} {raw}")


def api(m, path):
    return f"http://127.0.0.1:{PORTS[m]['web']}/api/v1{path}"


def node(m, path):
    return f"http://127.0.0.1:{PORTS[m]['nmos']}/x-nmos{path}"


def check(name, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + name + (f"  ({detail})" if detail != "" else ""), flush=True)
    if not ok:
        failures.append(name)


def wait(what, f, timeout=15):
    end = time.time() + timeout
    while time.time() < end:
        try:
            v = f()
            if v:
                return v
        except Exception:
            pass
        time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for {what}")


def handover(m):
    return call("GET", api(m, "/handover"))[1]


def multiviewer(name, extra=None, binary=None):
    env = dict(os.environ)
    for k in ["LM_HANDOVER", "MV_CONFIG_FILE"]:
        env.pop(k, None)
    p = PORTS[name]
    env.update({
        "MXL_DOMAIN_SCAN_PATH": ROOT, "MV_OUTPUT_DOMAIN_DIR": f"{ROOT}/mv", "MV_STATE_DIR": f"{ROOT}/config",
        "MXL_CLEANUP_ON_EXIT": "true", "MV_BACKEND": "cpu", "MV_MAX_INPUTS": "4", "MV_OUTPUTS": "2",
        "MV_OUTPUT_FORMAT": os.environ.get("E2E_FORMAT", "640x360p50"), "MV_AUDIO_CHANNELS": "0", "MV_PREVIEW_FPS": "5",
        "NMOS_ENABLE": "true", "NMOS_REGISTRY_ADDRESS": "127.0.0.1", "NMOS_REGISTRY_PORT": str(REG),
        "NMOS_HOST_ADDRESS": host_address(), "NMOS_SEED": "handover-mv", "NMOS_PORT": str(p["nmos"]),
        "WEB_PORT": str(p["web"]), "TSL_UDP_PORT": str(p["tsl"]), "TSL_TCP_PORT": str(p["tsl"] + 1),
        "LOG_LEVEL": "info", "LOG_FORMAT": "text",
    })
    env.update(extra or {})
    proc = subprocess.Popen([f"{binary or BIN}/mxl-multiviewer"], env=env, stdout=open(f"{ROOT}/{name}.log", "a"), stderr=subprocess.STDOUT)
    procs.append(proc)
    wait(f"multiviewer {name}", lambda: proc.poll() is None and call("GET", api(name, "/info"))[0] == 200
         and call("GET", node(name, "/node/v1.3/receivers"))[0] == 200)
    return proc


def stop(proc, timeout=15):
    proc.send_signal(signal.SIGTERM)
    code = proc.wait(timeout)
    procs.remove(proc)
    return code


def registry_node_port(node_id):
    status, body, _ = call("GET", f"http://127.0.0.1:{REG + 1}/x-nmos/query/v1.3/nodes/{node_id}", ok=(200, 404))
    if status != 200:
        return None
    return int(body["href"].rstrip("/").rsplit(":", 1)[1])


def tsl(port, index, text, lh, rh):
    """TSL UMD 5.0 over UDP to display `index` (input index + 1); only an older A (1.5.1-lm.5 and
    before) listens."""
    raw = text.encode("ascii")
    display = struct.pack("<HHH", index, rh | (0 << 2) | (lh << 4), len(raw)) + raw
    body = struct.pack("<BBH", 0, 0x00, 0) + display
    socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(struct.pack("<H", len(body)) + body, ("127.0.0.1", port))


def patch_tally(m, receiver, sender, source):
    params = [{"connection_uri": f"ws://127.0.0.1:{WS}/x-nmos/events/ws", "connection_authorization": False,
               "ext_is_07_source_id": source, "ext_is_07_rest_api_url": f"http://127.0.0.1:{WS}/x-nmos/events/v1.0/sources/{source}/"}]
    call("PATCH", node(m, f"/connection/v1.1/single/receivers/{receiver}/staged"),
         {"sender_id": sender, "master_enable": True, "activation": {"mode": "activate_immediate"}, "transport_params": params})


def patch_video(m, receiver, flow, ok=(200,)):
    return call("PATCH", node(m, f"/connection/v1.2/single/receivers/{receiver}/staged"), {
        "master_enable": True, "activation": {"mode": "activate_immediate"},
        "transport_params": [{"mxl_domain_id": DOMAIN, "mxl_flow_id": flow}]}, ok=ok)


def tally_state(m, i):
    return call("GET", api(m, "/inputs"))[1]["inputs"][i - 1]["tally_state"]


def colours(i):
    """An input's tally colours: `tally_colours` (1.5.1-lm.6 on), else the TSL fields of older ones."""
    c = i.get("tally_colours") or {"lh": i["tsl_lh"], "rh": i["tsl_rh"], "text": i["tsl_text_tally"]}
    return (c["lh"], c["rh"], c["text"])


# Head 1: both inputs and a label, the overlay burned in (captions, borders, lamps, audio bars
# of unrouted audio; no clock: the time would differ between two grains 50 apart).
HEAD1 = {"version": 1, "name": "ho-show", "background": "#203040", "tiles": [
    {"id": "a", "input": 1, "rect": {"x": 0, "y": 0, "w": 0.5, "h": 0.5}, "umd_source": "manual", "umd_text": "CAM ONE"},
    {"id": "b", "input": 2, "rect": {"x": 0.5, "y": 0, "w": 0.5, "h": 0.5}, "umd_source": "tsl"},
    {"id": "c", "input": 2, "rect": {"x": 0, "y": 0.5, "w": 0.5, "h": 0.5}, "scale": "fill"},
    {"id": "l", "content": "label", "label_text": "HANDOVER", "rect": {"x": 0.5, "y": 0.5, "w": 0.5, "h": 0.5}}]}
HEAD2 = {"version": 1, "name": "ho-two", "tiles": [
    {"id": "a", "input": 2, "rect": {"x": 0, "y": 0, "w": 0.5, "h": 1}},
    {"id": "b", "input": 1, "rect": {"x": 0.5, "y": 0, "w": 0.5, "h": 1}}]}


def main():
    shutil.rmtree(ROOT, ignore_errors=True)
    os.makedirs(f"{ROOT}/src")
    os.makedirs(f"{ROOT}/config")
    json.dump({"id": DOMAIN, "label": "src"}, open(f"{ROOT}/src/domain_def.json", "w"))
    json.dump({"urn:x-mxl:option:history_duration/v1.0": 200000000}, open(f"{ROOT}/src/options.json", "w"))
    # Input 1 routed from the start (routes.json); input 2 is routed on A after B started.
    json.dump({"routes": [{"input": 1, "video": True, "enable": True, "domain_id": DOMAIN, "flow_id": FLOWS[0], "sender_id": ""}]},
              open(f"{ROOT}/config/routes.json", "w"))
    procs.append(subprocess.Popen([sys.executable, f"{HERE}/fake_registry.py", str(REG)], stderr=open(f"{ROOT}/registry.log", "w")))
    procs.append(subprocess.Popen([sys.executable, f"{HERE}/fake_is07_source.py", str(WS), str(CTL)], stderr=open(f"{ROOT}/is07.log", "w")))
    for i, flow in enumerate(FLOWS):
        procs.append(subprocess.Popen([f"{BIN}/mxl-mv-writer", "--domain", f"{ROOT}/src", "--flow", flow, "--width", "320", "--height", "180",
                                       "--rate", "50", "--y", str(200 + 300 * i), "--y2", str(700 - 300 * i), "--moving", "50"]))
    time.sleep(0.5)

    # A standby with nobody writing its flows starts active (after a reboot, or the old one gone).
    lonely = multiviewer("b", {"LM_HANDOVER": "standby"})
    check("a standby without another writer starts active", handover("b")["phase"] in ("active", "activating"), handover("b")["phase"])
    stop(lonely)
    shutil.rmtree(f"{ROOT}/mv", ignore_errors=True)

    old_bin = os.environ.get("E2E_OLD_BIN") or None
    a = multiviewer("a", binary=old_bin)
    print(f"     A: {call('GET', api('a', '/info'))[1].get('version')}{' (' + old_bin + ')' if old_bin else ''}", flush=True)
    info = call("GET", api("a", "/info"))[1]
    node_id, receivers = info["node_id"], info["receivers"]
    wait("A registered", lambda: registry_node_port(node_id) == PORTS["a"]["nmos"])
    # The heads report their flows with their first frame.
    outputs = wait("A's heads", lambda: all(o["video_flow_id"] for o in call("GET", api("a", "/outputs"))[1]["outputs"]) and
                   call("GET", api("a", "/outputs"))[1]["outputs"])
    heads = [o["video_flow_id"] for o in outputs]
    check("A writes two heads", all(heads) and len(set(heads)) == 2, heads)
    head1_format = os.environ.get("E2E_HEAD1_FORMAT")
    if head1_format:
        # The dev VM: a head's format changed at run time; B's configuration still names the
        # start format, whose flow nobody writes now.
        configured = heads[0]
        call("PUT", api("a", "/outputs/1"), {"format": head1_format})
        def changed():
            now = call("GET", api("a", "/outputs"))[1]["outputs"]
            return now if now[0]["video_flow_id"] not in ("", configured) and now[0]["format"] == head1_format else None
        outputs = wait("A's head 1 in its new format", changed)
        heads = [o["video_flow_id"] for o in outputs]
        check(f"A's head 1 runs {head1_format}, another flow than configured", heads[0] != configured and len(set(heads)) == 2,
              [(o["format"], o["video_flow_id"]) for o in outputs])
        time.sleep(0.5)
    call("POST", f"http://127.0.0.1:{CTL}/state?source={SRC_PGM}&value=true", b"")
    call("POST", f"http://127.0.0.1:{CTL}/state?source={SRC_PVW}&value=false", b"")
    patch_tally("a", receivers[0]["tally_program"], SND_PGM, SRC_PGM)
    patch_tally("a", receivers[0]["tally_preview"], SND_PVW, SRC_PVW)
    wait("A's IS-07 tally", lambda: tally_state("a", 1) == {"program": True, "preview": False, "link": "ok", "path": "is07"} or
         tally_state("a", 1)["program"] and tally_state("a", 1)["link"] == "ok")

    b = multiviewer("b", {"LM_HANDOVER": "standby"})
    st = handover("b")
    check("B is a standby", st["phase"] == "standby" and not st["registered"], st)
    if st["phase"] != "standby":
        raise RuntimeError("B started active next to A")
    check("A is active", handover("a")["phase"] == "active")
    code, _, headers = call("PUT", api("b", "/tally"), {"inputs": [{"input": 1, "rh": 1}]}, ok=(503,))
    check("a standby refuses control (503, Retry-After)", code == 503 and headers.get("Retry-After") == "1", code)
    code, _, _ = patch_video("b", receivers[1]["video"], FLOWS[1], ok=(500, 501))
    check("a standby refuses IS-05", code in (500, 501), code)
    check("the standby didn't register", registry_node_port(node_id) == PORTS["a"]["nmos"])

    # What B doesn't have from its start: A's layouts, overlay mode, tally, the route of input 2.
    call("PUT", api("a", "/outputs/1"), {"layout_doc": HEAD1})
    call("PUT", api("a", "/outputs/2"), {"layout_doc": HEAD2, "overlay": "none"})
    patch_video("a", receivers[1]["video"], FLOWS[1])
    # TSL to input 3 (display 2, on no head): only an older A takes it.
    for _ in range(3):
        tsl(PORTS["a"]["tsl"], 2, "TSL THREE", 2, 1)
        time.sleep(0.05)
    call("PUT", api("a", "/tally"), {"inputs": [{"input": 2, "lh": 2, "rh": 1, "text": 3}]})
    time.sleep(1.5)
    a_inputs = call("GET", api("a", "/inputs"))[1]["inputs"]

    # Every grain of both heads from now on, over the whole handover.
    sums = [subprocess.Popen([f"{BIN}/mxl-mv-sums", f"{ROOT}/mv", flow, os.environ.get("E2E_SECONDS", "14")], stdout=subprocess.PIPE, text=True)
            for flow in heads]
    procs.extend(sums)
    time.sleep(float(os.environ.get("E2E_BEFORE", "1.5")))
    a_late = [(o["late"], o["missed"]) for o in call("GET", api("a", "/outputs"))[1]["outputs"]]

    t0 = time.time()
    frozen = call("POST", api("a", "/handover/freeze"), {"timeout_ms": 20000})[1]
    code, _, _ = call("PUT", api("a", "/outputs/1"), {"layout": "2x2"}, ok=(503,))
    check("a frozen multiviewer refuses control", code == 503, code)
    code, _, _ = patch_video("a", receivers[2]["video"], FLOWS[0], ok=(500, 501))
    check("a frozen multiviewer refuses IS-05", code in (500, 501), code)
    snapshot = frozen["snapshot"]
    check("the snapshot has the layouts, heads, tally, routes and tally connections",
          any(l["name"] == "ho-show" for l in snapshot["layouts"]["layouts"]) and snapshot["heads"][1]["overlay"] == "none"
          and len(snapshot["routes"]) == 2 and len(snapshot["tally_connections"]) == 2 and len(snapshot["tally"]) >= 2,
          json.dumps({k: v for k, v in snapshot.items() if k != "layouts"})[:400])
    if not any(t["input"] == 3 for t in snapshot["tally"]):
        # As 1.5.1-lm.5 hands over an input with TSL tally.
        snapshot["tally"].append({"input": 3, "text": "TSL THREE", "lh": 2, "rh": 1, "text_tally": 0, "path": "tsl",
                                  "is07_active": [False, False], "is07_value": [False, False], "is07_lost": [False, False]})
    check("the snapshot has TSL tally of input 3 (lm.5's, or as lm.5 writes it)",
          any(t["input"] == 3 and t["path"] == "tsl" for t in snapshot["tally"]), [t for t in snapshot["tally"] if t["input"] == 3])
    loaded = call("POST", api("b", "/handover/load"), json.dumps(snapshot).encode())[1]
    check("state loaded without warnings", loaded["warnings"] == [], loaded["warnings"])
    check("the snapshot has A's head formats", [h["format"] for h in snapshot["heads"]] == [o["format"] for o in outputs],
          [h["format"] for h in snapshot["heads"]])
    wait("B ready", lambda: handover("b")["ready"])
    ready_s = time.time() - t0
    # B's IS-07 receivers are subscribed: a change reaches it.
    call("POST", f"http://127.0.0.1:{CTL}/state?source={SRC_PVW}&value=true", b"")
    wait("B follows IS-07", lambda: tally_state("b", 1)["preview"] and tally_state("b", 1)["program"], 5)
    check("B's tally receivers follow their source", True)
    call("POST", f"http://127.0.0.1:{CTL}/state?source={SRC_PVW}&value=false", b"")
    wait("both back", lambda: not tally_state("b", 1)["preview"] and not tally_state("a", 1)["preview"], 5)
    time.sleep(0.3)

    st = handover("a")
    rate = st["grain_rate"]
    at = st["index"] + math.ceil(rate["numerator"] / rate["denominator"])
    call("POST", api("a", "/handover/release"), {"at": at})
    call("POST", api("b", "/handover/activate"), {"at": at})
    wait("B writes", lambda: handover("b")["last_written"] >= at)
    st_a = handover("a")
    check("A released at the grain", st_a["phase"] == "released" and st_a["last_written"] == at - 1, st_a)
    check("A stopped", stop(a) == 143)
    check("A deregistered", registry_node_port(node_id) is None)
    call("POST", api("b", "/handover/register"), {})
    wait("B registered", lambda: registry_node_port(node_id) == PORTS["b"]["nmos"], 10)
    took = time.time() - t0
    check("B is active and registered", handover("b")["phase"] == "active" and handover("b")["registered"])
    check("the output domain stayed", os.path.isdir(f"{ROOT}/mv"))
    print(f"     handover at grain {at}: ready {ready_s:.2f} s, {took:.2f} s from freeze to registered", flush=True)

    outs = call("GET", api("b", "/outputs"))[1]["outputs"]
    check("B shows A's layouts and overlay modes", [(o["layout"], o["overlay"]) for o in outs] == [("ho-show", "burned"), ("ho-two", "none")],
          [(o["layout"], o["overlay"]) for o in outs])
    check("B writes A's flows", [o["video_flow_id"] for o in outs] == heads, [(o["format"], o["video_flow_id"]) for o in outs])
    b_inputs = call("GET", api("b", "/inputs"))[1]["inputs"]
    for i in range(2):
        same = {k: (a_inputs[i][k], b_inputs[i][k]) for k in ("tally", "tally_state")}
        same["colours"] = (colours(a_inputs[i]), colours(b_inputs[i]))
        check(f"B has A's tally of input {i + 1}", all(x == y for x, y in same.values()), same)
    check("B ignores the TSL tally of input 3", colours(b_inputs[2]) == (0, 0, 0) and b_inputs[2]["tally"] == 0
          and b_inputs[2]["tally_state"]["path"] == "none" and not any(k.startswith("tsl_") for k in b_inputs[2]),
          (colours(b_inputs[2]), b_inputs[2]["tally_state"]))
    tile_b = [l for l in call("GET", api("b", "/layouts"))[1]["layouts"] if l["name"] == "ho-show"][0]["tiles"][1]
    check("B's TSL caption tile is fixed text", (tile_b["umd_source"], tile_b["umd_text"]) == ("manual", "MV In 2"), tile_b)
    check("B reads A's route of input 2", b_inputs[1]["video"]["flow_id"] == FLOWS[1] and b_inputs[1]["video"]["state"] != "not_routed",
          b_inputs[1]["video"])
    active = call("GET", node("b", f"/connection/v1.1/single/receivers/{receivers[0]['tally_program']}/active"))[1]
    check("B's tally receiver has A's connection", active["master_enable"] and active["transport_params"][0]["ext_is_07_source_id"] == SRC_PGM)

    for h, proc in enumerate(sums):
        # A head at another rate than the handover's: its grains by their time; the inputs
        # repeat every second, so a head's picture every `period` grains.
        fps = outputs[h]["format"].split("p")[-1].split("i")[-1]
        period = round(float(fps))
        at_h = math.ceil(at * period * rate["denominator"] / rate["numerator"])
        out, _ = proc.communicate(timeout=30)
        procs.remove(proc)
        rows = [l.split() for l in out.splitlines() if l.strip() and l.split()[0].isdigit()]
        idx = [int(r[0]) for r in rows]
        gaps = [(p, n) for p, n in zip(idx, idx[1:]) if n != p + 1]
        bad = [r for r in rows if len(r) != 3 or r[2] != "0"]
        name = f"head {h + 1}"
        check(f"{name}: grains around the handover", idx and idx[0] < at_h - period and idx[-1] > at_h + 2 * period, f"{idx[:1]}..{idx[-1:]} at {at_h}")
        # Around the switch (50 grains before to 150 after) strictly; elsewhere a grain late by more
        # than four grains is the machine's load (one process alone shows it as well): reported.
        near = [r for r in rows if at_h - period <= int(r[0]) < at_h + 3 * period]
        check(f"{name}: no grain missing", not gaps, gaps[:5])
        check(f"{name}: no grain missing or invalid around the switch", len(near) == 4 * period and all(len(r) == 3 and r[2] == "0" for r in near),
              f"{len(near)} grains, {[(int(r[0]) - at_h, r[2]) for r in near if len(r) != 3 or r[2] != '0'][:8]} (grain - at)")
        print(f"     {name} ({outputs[h]['format']}): invalid elsewhere (late more than four grains): "
              f"{[(int(r[0]) - at_h, r[2]) for r in bad][:8]} (grain - at)", flush=True)
        hashes = {int(r[0]): r[1] for r in rows if len(r) == 3 and r[2] == "0"}
        pairs = [(i, hashes.get(i), hashes.get(i - period)) for i in range(at_h, at_h + 2 * period)]
        diff = [p for p in pairs if not p[1] or p[1] != p[2]]
        check(f"{name}: B draws what A drew (grain i = grain i - {period}, {2 * period} grains from the switch)", not diff,
              f"{len(diff)} differ: {diff[:3]}")
        moving = len({hashes.get(i) for i in range(at_h, at_h + period)})
        check(f"{name}: the picture changes every grain (period {period})", moving == period, moving)
        before = [(i, hashes.get(i), hashes.get(i - period)) for i in range(at_h - period, at_h)]
        print(f"     {name}: {len(rows)} grains, A's own last {period} vs {period} before: "
              f"{sum(1 for p in before if p[1] and p[1] == p[2])}/{period} equal", flush=True)

    print(f"     late/missed frames per head: A before the freeze {a_late}, B at the end "
          f"{[(o['late'], o['missed']) for o in call('GET', api('b', '/outputs'))[1]['outputs']]}", flush=True)
    code, _, _ = call("PUT", api("b", "/outputs/1"), {"layout": "ho-two"})
    check("B takes control", code == 200)
    book = json.load(open(f"{ROOT}/config/layouts.json"))
    check("B saves its state", book["heads"].get("1") == "ho-two" or book.get("heads", {}).get("1") == "ho-two", book.get("heads"))
    log = open(f"{ROOT}/a.log").read()
    check("A left the state and the output domain to B", "leaving the state and the output domain" in log)
    check("B stops and cleans up", stop(b) == 143 and not os.path.isdir(f"{ROOT}/mv"))


if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        failures.append(str(e))
        print(f"FAIL {e}", flush=True)
    finally:
        for p in procs:
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
        for p in procs:
            try:
                p.wait(10)
            except Exception:
                p.kill()
        if failures:
            for name in ("a", "b"):
                path = f"{ROOT}/{name}.log"
                if os.path.exists(path):
                    print(f"--- {name}.log (tail)")
                    print("".join(open(path).readlines()[-40:]))
    print(f"{len(failures)} failure(s)")
    sys.exit(1 if failures else 0)
