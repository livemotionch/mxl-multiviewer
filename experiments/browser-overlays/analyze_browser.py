#!/usr/bin/env python3
"""Sync in the browser, from browser.py's log of a client page with probe=1.

  analyze_browser.py sync-align=1.json [more.json ...]

Per presented frame the page logged the grain index (from the RTP timestamp), the layout it
drew, the layout the picture shows (probe), input 1's tally and channel-1 meter as drawn, and
whether input 1's tile is white (the test source's flash). Reports:
  - wrong-border frames: drawn layout != picture layout, per layout switch;
  - how early a tally change / layout switch arrives over the feed before its picture is
    presented (what an unaligned overlay is off by);
  - frames from the flash to the drawn meter rising (meter-to-picture);
  - how far the feed runs ahead of the picture.
"""
import json
import statistics
import sys


def stats(values):
    values = [v for v in values if v is not None]
    if not values:
        return None
    return {"n": len(values), "min": round(min(values), 1), "median": round(statistics.median(values), 1), "max": round(max(values), 1)}


def analyze(path):
    d = json.load(open(path))
    s = d["stats"]
    frames = s["presented"]
    frames = [f for f in frames if f.get("pn")]
    by_idx = {}
    for f in frames:
        by_idx.setdefault(f["idx"], f)
    idxs = sorted(by_idx)
    # wrong borders: drawn layout name differs from the picture's (probe score must be clear)
    wrong = [f for f in frames if f["ps"] >= 0.6 and f["dn"] != f["pn"]]
    switches = []
    for a in s["layoutArrivals"][1:]:
        near = [f for f in frames if a["i"] - 50 <= f["idx"] < a["i"] + 50]
        bad = [f for f in near if f["ps"] >= 0.6 and f["dn"] != f["pn"]]
        shown = next((f for f in frames if f["idx"] >= a["i"]), None)
        switches.append({"to": a["name"], "wrong_frames": len(bad), "early_ms": round(shown["t"] - a["at"], 1) if shown else None})
    early_tally = []
    for a in s["stateArrivals"]:
        shown = next((f for f in frames if f["idx"] >= a["i"]), None)
        if shown:
            early_tally.append(shown["t"] - a["at"])
    # tally of input 1 as drawn: frames from the state's index to the first frame drawing it
    drawn_tally = []
    for a in s["stateArrivals"]:
        want = a["tally"][0] if a["tally"] else None
        after = [f for f in frames if f["idx"] >= a["i"] - 10][:60]
        prev = next((f["tally1"] for f in reversed(frames) if f["idx"] < a["i"] - 10), None)
        if want is None or want == prev:
            continue
        hit = next((f for f in after if f["tally1"] == want), None)
        if hit:
            drawn_tally.append(hit["idx"] - a["i"])
    # meters: flash -> drawn ch1 above -12 dBFS
    meter = []
    for k, f in enumerate(frames):
        if f["f1"] is not None and f["f1"] > 200 and k > 0 and (frames[k - 1]["f1"] or 0) <= 200:
            rise = next((g["idx"] - f["idx"] for g in frames[max(0, k - 25):k + 25] if g["m1"] is not None and g["m1"] > -12 and g["idx"] >= f["idx"] - 25), None)
            meter.append(rise)
    lead = [f["newest"] - f["idx"] for f in frames]
    # Ground truth by grain index: the layout and input 1's tally the multiviewer applied to
    # the grain of each presented picture. The probe checks the index mapping itself.
    lays = sorted(s["layoutArrivals"], key=lambda a: a["i"])
    tals = sorted(s["stateArrivals"], key=lambda a: a["i"])
    def at(lst, idx):
        found = None
        for a in lst:
            if a["i"] <= idx:
                found = a
        return found
    judged = [f for f in frames if at(lays, f["idx"]) and f["idx"] >= lays[0]["i"] + 50]
    mapping = [f for f in judged if f["ps"] >= 0.6]
    mapping_ok = sum(1 for f in mapping if f["pn"] == at(lays, f["idx"])["name"])
    wrong_layout = sum(1 for f in judged if f["dn"] != at(lays, f["idx"])["name"])
    tjudged = [f for f in frames if at(tals, f["idx"]) and f["idx"] >= tals[0]["i"]]
    wrong_tally = sum(1 for f in tjudged if f["tally1"] != at(tals, f["idx"])["tally"][0])
    return {
        "file": path.split("/")[-1], "frames": len(frames), "fps": d["summary"]["fps"],
        "index_mapping_ok": f"{mapping_ok}/{len(mapping)}",
        "wrong_layout_frames": f"{wrong_layout}/{len(judged)} over {len(lays) - 1} switches",
        "wrong_tally_frames": f"{wrong_tally}/{len(tjudged)} over {len(tals)} changes",
        "probe_mismatch_frames": len(wrong), "switches": switches,
        "tally_feed_early_ms": stats(early_tally), "tally_drawn_vs_index_frames": stats(drawn_tally),
        "layout_feed_early_ms": stats([x["early_ms"] for x in switches]),
        "meter_rise_vs_flash_frames": stats(meter), "feed_lead_frames": stats(lead),
    }


if __name__ == "__main__":
    for p in sys.argv[1:]:
        print(json.dumps(analyze(p)))
