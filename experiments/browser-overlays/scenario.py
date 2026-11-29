#!/usr/bin/env python3
"""Browser-overlay experiment: layouts, TSL labels and tally, scripted changes, feed log.

  scenario.py layouts                 install exp-2x2, exp-3x3 (tile 9 a clock), exp-4x4, exp-2+8
                                      (8 meter channels per tile, UMD from TSL)
  scenario.py labels                  TSL labels "CAM n" for 16 inputs, all tally off
  scenario.py layout NAME             switch head 1 to NAME
  scenario.py tally PGM,PVW           static tally: RH red on PGM, LH green on PVW
  scenario.py script --seconds N      tally change every 1.5 s, layout switch every 4 s
  scenario.py feedlog --seconds N --out FILE   log the feed (arrival time, kind, bytes, index)
"""
import argparse
import asyncio
import json
import socket
import struct
import sys
import time
import urllib.request

API = "http://127.0.0.1:8110"
TSL = ("127.0.0.1", 8910)
LAYOUTS = ["exp-2x2", "exp-3x3", "exp-4x4", "exp-2+8"]


def http(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(API + path, data=data, method=method, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=5) as r:
        return r.read()


def install_layouts():
    presets = json.loads(http("GET", "/api/v1/presets"))["layouts"]
    for name in ["2x2", "3x3", "4x4", "2+8"]:
        layout = next(l for l in presets if l["name"] == name)
        layout["name"] = "exp-" + name
        for tile in layout["tiles"]:
            if tile["content"] == "input":
                tile["audio_bars"] = True
                tile["audio_bar_channels"] = 8
                tile["umd_source"] = "tsl"
        if name == "3x3":
            clock = layout["tiles"][8]
            clock["content"] = "clock"
            clock["clock_style"] = "digital"
            clock["clock_zone"] = "utc"
            clock["timecode_rate"] = "50"
        http("PUT", "/api/v1/layouts/" + urllib.request.quote(layout["name"], safe=""), layout)
        print("installed", layout["name"])
        if name == "4x4":
            # The same without meters: an overlay that only changes with tally and labels.
            layout["name"] = "exp-4x4-nometers"
            for tile in layout["tiles"]:
                tile["audio_bars"] = False
            http("PUT", "/api/v1/layouts/exp-4x4-nometers", layout)
            print("installed", layout["name"])


def tsl_packet(displays):
    """TSL UMD 5.0 over UDP: PBC, VER, FLAGS (ASCII), SCREEN 0, display messages."""
    body = b""
    for index, (text, rh, text_tally, lh) in displays:
        control = (rh & 3) | ((text_tally & 3) << 2) | ((lh & 3) << 4)
        raw = text.encode("ascii")
        body += struct.pack("<HHH", index, control, len(raw)) + raw
    head = struct.pack("<BBH", 0, 0, 0)
    return struct.pack("<H", len(head) + len(body)) + head + body


class Tally:
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.state = {n: ["CAM %d" % n, 0, 0, 0] for n in range(1, 17)}

    def send(self):
        self.sock.sendto(tsl_packet([(n - 1, tuple(v)) for n, v in self.state.items()]), TSL)


def set_layout(name):
    http("PUT", "/api/v1/outputs/1", {"layout": name})


def script(seconds, out):
    tally = Tally()
    tally.send()
    events = []
    start = time.time()
    k = 0
    next_tally = start + 1.0
    next_layout = start + 4.0
    li = 0
    while time.time() < start + seconds:
        now = time.time()
        if now >= next_tally:
            # Programme (RH red) moves to the next input; preview (LH green) one further.
            pgm = 1 + k % 4
            pvw = 1 + (k + 1) % 4
            for n, v in tally.state.items():
                v[1] = 1 if n == pgm else 0
                v[3] = 2 if n == pvw else 0
            tally.send()
            events.append({"t": now, "kind": "tally", "pgm": pgm, "pvw": pvw})
            k += 1
            next_tally += 1.5
        if now >= next_layout:
            li = (li + 1) % len(LAYOUTS)
            set_layout(LAYOUTS[li])
            events.append({"t": now, "kind": "layout", "name": LAYOUTS[li]})
            next_layout += 4.0
        time.sleep(0.005)
    if out:
        json.dump(events, open(out, "w"))


async def feedlog(seconds, out):
    import websockets
    rows = []
    async with websockets.connect("ws://127.0.0.1:8110/api/v1/feed", max_size=None) as ws:
        end = time.time() + seconds
        while time.time() < end:
            try:
                msg = await asyncio.wait_for(ws.recv(), timeout=1)
            except asyncio.TimeoutError:
                continue
            t = time.time()
            if isinstance(msg, bytes):
                index = struct.unpack_from("<Q", msg, 4)[0]
                at = struct.unpack_from("<Q", msg, 20)[0]
                # input 1, channel 1 ppm (first input block)
                ppm1 = struct.unpack_from("<h", msg, 32)[0] / 100 if len(msg) > 34 and msg[29] == 1 else None
                rows.append({"t": t, "kind": "m", "bytes": len(msg) + 4, "i": index, "at": at, "ppm1": ppm1})
            else:
                m = json.loads(msg)
                row = {"t": t, "kind": m["t"], "bytes": len(msg) + 4, "i": m.get("i")}
                if m["t"] == "state":
                    row["changed"] = m["changed"]
                    row["tally"] = {x["n"]: x["tally"] for x in m["inputs"]}
                if m["t"] == "layout":
                    row["name"] = m["name"]
                    row["v"] = m["v"]
                    row["px"] = m["px"]
                if m["t"] == "m":
                    row["at"] = m["at"]
                    row["ppm1"] = next((r[2] for r in m["l"] if r[0] == 1), None)
                rows.append(row)
    json.dump(rows, open(out, "w"))
    kinds = {}
    for r in rows:
        kinds.setdefault(r["kind"], [0, 0])
        kinds[r["kind"]][0] += 1
        kinds[r["kind"]][1] += r["bytes"]
    print(json.dumps({k: {"msgs_per_s": v[0] / seconds, "bytes_per_s": v[1] / seconds} for k, v in kinds.items()}))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("cmd")
    p.add_argument("name", nargs="?")
    p.add_argument("--seconds", type=float, default=30)
    p.add_argument("--out", default="")
    a = p.parse_args()
    if a.cmd == "layouts":
        install_layouts()
    elif a.cmd == "labels":
        Tally().send()
    elif a.cmd == "layout":
        set_layout(a.name)
    elif a.cmd == "tally":
        # tally PGM,PVW: RH red on PGM, LH green on PVW (static, for the encoder runs)
        pgm, pvw = (int(x) for x in a.name.split(","))
        t = Tally()
        t.state[pgm][1] = 1
        t.state[pvw][3] = 2
        t.send()
    elif a.cmd == "script":
        script(a.seconds, a.out)
    elif a.cmd == "feedlog":
        asyncio.run(feedlog(a.seconds, a.out))
    else:
        sys.exit("unknown command")


if __name__ == "__main__":
    main()
