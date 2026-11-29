#!/usr/bin/env python3
"""Chrome (headless, GPU off) on the client page: CPU of the browser, draw time, sync log.

  browser.py --url "http://127.0.0.1:8080/?probe=1" --seconds 60 --out stats.json
             [--size 1920x1080] [--screenshot shot.png] [--chrome /usr/bin/google-chrome]

Launches Chrome itself (so the CPU of its whole process tree can be read from /proc), drives
it over the DevTools protocol (Playwright connect_over_cdp), waits for video, measures for
--seconds, then writes window.__mv.stats and a summary.
"""
import argparse
import json
import os
import shutil
import subprocess
import tempfile
import time

from playwright.sync_api import sync_playwright

HZ = os.sysconf("SC_CLK_TCK")


def tree(root):
    children = {}
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/stat") as f:
                stat = f.read()
        except OSError:
            continue
        fields = stat[stat.rindex(")") + 2:].split()
        children.setdefault(int(fields[1]), []).append((int(pid), stat[stat.index("(") + 1:stat.rindex(")")], int(fields[11]) + int(fields[12])))
    out = {}
    todo = [root]
    while todo:
        pid = todo.pop()
        for child, name, ticks in children.get(pid, []):
            out[child] = (name, ticks)
            todo.append(child)
    try:
        with open(f"/proc/{root}/stat") as f:
            stat = f.read()
        fields = stat[stat.rindex(")") + 2:].split()
        out[root] = ("chrome", int(fields[11]) + int(fields[12]))
    except OSError:
        pass
    return out


def proc_type(pid):
    try:
        with open(f"/proc/{pid}/cmdline", "rb") as f:
            args = f.read().split(b"\0")
    except OSError:
        return "?"
    for a in args:
        if a.startswith(b"--type="):
            return a[7:].decode()
    return "browser"


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--url", required=True)
    p.add_argument("--seconds", type=float, default=30)
    p.add_argument("--warmup", type=float, default=6)
    p.add_argument("--size", default="1920x1080")
    p.add_argument("--out", default="")
    p.add_argument("--screenshot", default="")
    p.add_argument("--chrome", default="/usr/bin/google-chrome")
    p.add_argument("--port", type=int, default=9333)
    p.add_argument("--gpu", action="store_true", help="leave the GPU on (default: --disable-gpu)")
    a = p.parse_args()
    w, h = (int(v) for v in a.size.split("x"))
    profile = tempfile.mkdtemp(prefix="mvchrome-")
    args = [a.chrome, "--headless=new", f"--remote-debugging-port={a.port}", f"--user-data-dir={profile}", f"--window-size={w},{h}",
            "--autoplay-policy=no-user-gesture-required", "--no-first-run", "--no-default-browser-check", "--hide-scrollbars",
            "--force-device-scale-factor=1", "--disable-features=WebRtcHideLocalIpsWithMdns", "about:blank"]
    if not a.gpu:
        args.insert(1, "--disable-gpu")
    chrome = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        with sync_playwright() as pw:
            for _ in range(50):
                try:
                    browser = pw.chromium.connect_over_cdp(f"http://127.0.0.1:{a.port}")
                    break
                except Exception:
                    time.sleep(0.2)
            page = browser.contexts[0].pages[0]
            page.set_viewport_size({"width": w, "height": h})
            page.goto(a.url)
            page.wait_for_function("window.__mv && window.__mv.stats.frames > 20", timeout=30000)
            time.sleep(a.warmup)
            page.evaluate("window.__mv.stats.drawMs.length = 0; window.__mv.stats.frames0 = window.__mv.stats.frames; window.__mv.stats.bytes0 = window.__mv.stats.feedBytes")
            t0 = tree(chrome.pid)
            w0 = time.time()
            time.sleep(a.seconds)
            t1 = tree(chrome.pid)
            wall = time.time() - w0
            stats = page.evaluate("""() => { const s = window.__mv.stats; return {
                frames: s.frames - s.frames0, feedBytes: s.feedBytes - s.bytes0, drawMs: s.drawMs, presented: s.presented,
                layoutArrivals: s.layoutArrivals, stateArrivals: s.stateArrivals, meterMsgs: s.meterMsgs,
                video: [document.getElementById('video').videoWidth, document.getElementById('video').videoHeight] }; }""")
            if a.screenshot:
                page.screenshot(path=a.screenshot)
            browser.close()
    finally:
        chrome.terminate()
        try:
            chrome.wait(5)
        except subprocess.TimeoutExpired:
            chrome.kill()
        shutil.rmtree(profile, ignore_errors=True)
    by_type = {}
    for pid, (name, ticks) in t1.items():
        d = ticks - t0.get(pid, (name, 0))[1]
        kind = proc_type(pid)
        by_type[kind] = by_type.get(kind, 0) + d
    draw = sorted(stats["drawMs"])
    summary = {
        "url": a.url, "size": a.size, "seconds": round(wall, 1), "video": stats["video"],
        "fps": round(stats["frames"] / wall, 1),
        "cpu_pct": {k: round(100 * v / HZ / wall, 1) for k, v in by_type.items()},
        "cpu_pct_total": round(100 * sum(by_type.values()) / HZ / wall, 1),
        "draw_ms_mean": round(sum(draw) / len(draw), 3) if draw else None,
        "draw_ms_p95": round(draw[int(len(draw) * 0.95)], 3) if draw else None,
        "feed_bytes_per_s": round(stats["feedBytes"] / wall),
    }
    print(json.dumps(summary))
    if a.out:
        json.dump({"summary": summary, "stats": stats}, open(a.out, "w"))


if __name__ == "__main__":
    main()
