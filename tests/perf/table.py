#!/usr/bin/env python3
"""results.jsonl as a table: table.py [label ...]"""
import json, sys, os
labels = sys.argv[1:]
rows = [json.loads(l) for l in open(os.environ.get("MVBENCH", os.path.expanduser("~/mvbench")) + "/results.jsonl")]
for r in rows:
    if labels and r["label"] not in labels:
        continue
    hs = r["heads"]
    fr = "/".join(str(h["frames"]) for h in hs)
    late = sum(h["late"] for h in hs); missed = sum(h["missed"] for h in hs)
    comp = "/".join(f'{h["compose_ms"]:.1f}' if h["compose_ms"] is not None else "-" for h in hs)
    prev = "/".join(f'{h["preview_ms"]:.1f}' for h in hs if h["preview_ms"] is not None) or "-"
    t = r["threads_pct"]
    th = " ".join(f'{k.replace("mv-","").replace("*","")}={v:.0f}' for k, v in t.items() if v >= 1)
    print(f'{r["label"]:6} {r["layouts"]:16} {r["format"][:23]:23} in={r["inputs"]:2} prev={r["preview"]:5} cpu={r["cpu_pct"]:6.1f}% frames={fr} late={late} missed={missed} compose={comp} prev={prev} | {th}')
