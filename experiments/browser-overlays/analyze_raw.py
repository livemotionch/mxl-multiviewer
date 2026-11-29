#!/usr/bin/env python3
"""Burned-in sync from a raw capture of the head (y4m, consecutive grains) and the feed log.

  analyze_raw.py --y4m head.y4m --first-index N --feed feed.json [--out result.json]

The feed log (scenario.py feedlog) gives, per grain index, the layout and the tally the
multiviewer applied. The capture shows what was burned in. Per frame:
  - picture layout: which layout's tiles show their inputs' palette colours;
  - overlay layout: whether the UMD band of that layout is there (dark band at the bottom of
    each tile) - after a switch the overlay thread may still draw the old layout;
  - tally: the border colour at the left edge of the programme tile;
  - meters: amber pixels in input 1's bar area, against input 1's white flash.
"""
import argparse
import json

import numpy as np

PALETTE = np.array([[200, 40, 40], [40, 160, 40], [40, 60, 200], [200, 180, 30], [160, 40, 160], [30, 170, 170], [220, 120, 30], [110, 110, 110],
                    [120, 30, 30], [30, 90, 30], [30, 30, 110], [120, 110, 20], [90, 20, 90], [20, 100, 100], [230, 160, 160], [160, 200, 230]], float)


def frames(path):
    with open(path, "rb") as f:
        header = f.readline().decode().split()
        w = int(next(x[1:] for x in header if x.startswith("W")))
        h = int(next(x[1:] for x in header if x.startswith("H")))
        size = w * h * 3 // 2
        while True:
            line = f.readline()
            if not line:
                return
            data = f.read(size)
            if len(data) < size:
                return
            buf = np.frombuffer(data, np.uint8)
            y = buf[:w * h].reshape(h, w)
            u = buf[w * h:w * h + w * h // 4].reshape(h // 2, w // 2)
            v = buf[w * h + w * h // 4:].reshape(h // 2, w // 2)
            yield w, h, y, u, v


def rgb(y, u, v, x, yy):
    Y = (float(y[yy, x]) - 16) / 219
    U = (float(u[yy // 2, x // 2]) - 128) / 224
    V = (float(v[yy // 2, x // 2]) - 128) / 224
    r = Y + 1.5748 * V
    g = Y - 0.1873 * U - 0.4681 * V
    b = Y + 1.8556 * U
    return np.clip(np.array([r, g, b]) * 255, 0, 255)


def nearest(c):
    return int(np.argmin(((PALETTE - c) ** 2).sum(1))) + 1


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--y4m", required=True)
    p.add_argument("--first-index", type=int, required=True)
    p.add_argument("--feed", required=True)
    p.add_argument("--out", default="")
    a = p.parse_args()
    feed = json.load(open(a.feed))
    layouts = [r for r in feed if r["kind"] == "layout"]
    tallies = [r for r in feed if r["kind"] == "state" and r.get("changed")]
    # Layout geometry from the feed (tile rects in head pixels), and the input of each tile
    # (exp-* presets: inputs in reading order; exp-3x3 tile 9 is a clock).
    geo = {}
    for l in layouts:
        tiles = []
        for k, t in enumerate(l["px"]):
            inp = k + 1
            if l["name"] == "exp-3x3" and k == 8:
                inp = 0
            tiles.append((inp, t["rect"], t["font"]))
        geo[l["name"]] = tiles
    applied = sorted(layouts, key=lambda r: r["i"])
    rows = []
    for k, (w, h, y, u, v) in enumerate(frames(a.y4m)):
        index = a.first_index + k
        cur = None
        for l in applied:
            if l["i"] <= index:
                cur = l
        # picture layout
        best, best_score = None, -1
        for name, tiles in geo.items():
            ok = n = 0
            for inp, (x0, y0, tw, th), _ in tiles:
                if not inp:
                    continue
                n += 1
                ok += nearest(rgb(y, u, v, x0 + tw // 2, y0 + int(th * 0.35))) == inp
            if n and ok / n > best_score:
                best, best_score = name, ok / n
        # overlay: the UMD band of each tile of the picture's layout is dark
        dark = n = 0
        for inp, (x0, y0, tw, th), font in geo[best]:
            if not inp:
                continue
            band = int(font * 1.35)
            n += 1
            dark += float(y[y0 + th - band // 2, x0 + tw // 2]) < 50
        overlay_ok = dark / max(1, n) > 0.7
        # tally border colour of tiles 1-4 (left edge, middle)
        border = {}
        for inp, (x0, y0, tw, th), _ in geo[best]:
            if 1 <= inp <= 4:
                c = rgb(y, u, v, x0 + 3, y0 + th // 2)
                border[inp] = "red" if c[0] > 170 and c[1] < 90 else "green" if c[1] > 150 and c[0] < 90 else "-"
        # input 1: flash (centre white) and amber pixels in the right third of the tile
        t1 = next(t for t in geo[best] if t[0] == 1)
        x0, y0, tw, th = t1[1]
        flash = float(y[y0 + int(th * 0.35), x0 + tw // 2]) > 200
        region_y = slice(y0 + 12, y0 + th - int(t1[2] * 1.5))
        region_x = slice(x0 + tw * 2 // 3, x0 + tw - 10)
        ys = y[region_y, region_x].astype(int)
        us = np.repeat(np.repeat(u[region_y.start // 2:region_y.stop // 2, region_x.start // 2:region_x.stop // 2], 2, 0), 2, 1)[:ys.shape[0], :ys.shape[1]].astype(int)
        vs = np.repeat(np.repeat(v[region_y.start // 2:region_y.stop // 2, region_x.start // 2:region_x.stop // 2], 2, 0), 2, 1)[:ys.shape[0], :ys.shape[1]].astype(int)
        amber = int(((ys > 120) & (us < 100) & (vs > 140) & (vs < 175)).sum())
        rows.append({"idx": index, "applied": cur["name"] if cur else None, "picture": best, "pscore": round(best_score, 2), "overlay_ok": overlay_ok,
                     "border": border, "flash": flash, "amber": amber})
    # Layout switches: frames from the switch index until the overlay matches the picture.
    switches = []
    for l in applied[1:]:
        after = [r for r in rows if r["idx"] >= l["i"]][:40]
        if not after:
            continue
        pic = next((r["idx"] - l["i"] for r in after if r["picture"] == l["name"]), None)
        wrong = 0
        for r in after:
            if r["overlay_ok"]:
                break
            wrong += 1
        switches.append({"to": l["name"], "i": l["i"], "picture_delay_frames": pic, "wrong_overlay_frames": wrong})
    # Tally: frames from the change index until the border shows it.
    tally = []
    for t in tallies:
        pgm = next((int(n) for n, c in t["tally"].items() if c == 1), None)
        if pgm is None:
            continue
        after = [r for r in rows if r["idx"] >= t["i"]][:40]
        d = next((r["idx"] - t["i"] for r in after if r["border"].get(pgm) == "red"), None)
        if after:
            tally.append({"i": t["i"], "pgm": pgm, "delay_frames": d})
    # Meters: from each flash to the first frame with many more amber pixels than before it.
    meters = []
    for k, r in enumerate(rows):
        if r["flash"] and (k == 0 or not rows[k - 1]["flash"]) and k >= 5:
            base = max(rows[j]["amber"] for j in range(k - 5, k))
            rise = next((rows[j]["idx"] - r["idx"] for j in range(k, min(len(rows), k + 25)) if rows[j]["amber"] > base + 40), None)
            meters.append({"flash_idx": r["idx"], "rise_frames": rise, "base_amber": base})
    result = {"frames": len(rows), "switches": switches, "tally": tally, "meters": meters}
    print(json.dumps(result))
    if a.out:
        json.dump({"result": result, "rows": rows}, open(a.out, "w"))


if __name__ == "__main__":
    main()
