#!/usr/bin/env python3
"""CPU of a process by thread group, and the multiviewer's counters, over an interval.

  measure.py --pid PID --seconds 30 [--metrics http://127.0.0.1:8110/metrics] [--label X]

Threads are grouped by name: mv-head1, mv-ovl1, mv-feed, mv-rd*, mv-au*, mv-pool (unnamed
tile workers and the rest). Prints one JSON line: % of one core per group and in all, and,
with --metrics, frames, late, missed and the mean compose time in the interval.
"""
import argparse
import json
import os
import re
import time
import urllib.request

HZ = os.sysconf("SC_CLK_TCK")


def threads(pid):
    out = {}
    for tid in os.listdir(f"/proc/{pid}/task"):
        try:
            with open(f"/proc/{pid}/task/{tid}/stat") as f:
                stat = f.read()
        except OSError:
            continue
        name = stat[stat.index("(") + 1:stat.rindex(")")]
        fields = stat[stat.rindex(")") + 2:].split()
        out[tid] = (name, int(fields[11]) + int(fields[12]))
    return out


def group(name):
    # main: mv-rd<n>/mv-au<n>; cpu-compose-perf: mv-in<n>/mv-aud<n>, tile workers mv-tile<n>.
    if re.match(r"mv-(rd|in)\d+", name):
        return "readers"
    if re.match(r"mv-(au|aud)\d+", name):
        return "audio"
    if re.match(r"mv-tile", name):
        return "tile workers"
    if name.startswith("mv-"):
        return name
    return "other (tile workers, http, main)"


def metrics(url):
    text = urllib.request.urlopen(url, timeout=5).read().decode()
    values = {}
    for line in text.splitlines():
        if line.startswith("#"):
            continue
        m = re.match(r'mxl_multiviewer_(\w+)(\{[^}]*\})? ([0-9.eE+-]+)', line)
        if m:
            values[m.group(1) + (m.group(2) or "")] = float(m.group(3))
    return values


def pick(values, prefix):
    return sum(v for k, v in values.items() if k.startswith(prefix))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--pid", type=int, required=True)
    p.add_argument("--seconds", type=float, default=30)
    p.add_argument("--metrics", default="")
    p.add_argument("--label", default="")
    a = p.parse_args()
    m0 = metrics(a.metrics) if a.metrics else {}
    t0 = threads(a.pid)
    w0 = time.time()
    time.sleep(a.seconds)
    t1 = threads(a.pid)
    w1 = time.time()
    m1 = metrics(a.metrics) if a.metrics else {}
    wall = w1 - w0
    groups = {}
    for tid, (name, ticks) in t1.items():
        before = t0.get(tid, (name, 0))[1]
        groups[group(name)] = groups.get(group(name), 0) + (ticks - before)
    result = {"label": a.label, "seconds": round(wall, 2)}
    result["cpu_pct"] = {k: round(100 * v / HZ / wall, 1) for k, v in sorted(groups.items())}
    result["cpu_pct_total"] = round(100 * sum(groups.values()) / HZ / wall, 1)
    if a.metrics:
        d = {k: m1.get(k, 0) - m0.get(k, 0) for k in m1}
        frames = pick(d, "output_frames_total")
        result["frames"] = int(frames)
        result["late"] = int(pick(d, "output_frames_late_total"))
        result["missed"] = int(pick(d, "output_frames_missed_total"))
        count = pick(d, "compose_seconds_count")
        result["compose_ms_mean"] = round(1000 * pick(d, "compose_seconds_sum") / count, 2) if count else None
        result["cpu_ms_per_frame"] = round(10 * result["cpu_pct_total"] * wall / frames, 2) if frames else None
        result["feed_msgs_per_s"] = round(pick(d, "feed_messages_total") / wall, 1)
        result["feed_bytes_per_s"] = round(pick(d, "feed_bytes_total") / wall)
    print(json.dumps(result))


if __name__ == "__main__":
    main()
