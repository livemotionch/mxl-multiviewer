#!/usr/bin/env python3
"""Encoder cost of burned-in overlays: x264 on a burned-in and a mosaic-only capture.

  video_quality.py --burned b.y4m --burned-first N --mosaic m.y4m --mosaic-first M --out q.json
                   [--bitrates 1000,2000,4000,6000] [--crf 23] [--frames 250]

Both captures are of the same head and layout, so frames with the same grain index (mod 100,
the test source's period) show the same tiles; they differ where the overlay is. That gives
the overlay mask. Then each capture is encoded with libx264 as a WebRTC preview would be
(veryfast, zerolatency, no B-frames, GOP 50) at constant quality (bitrate) and at constant
bitrate (PSNR of the whole frame, of the video area outside the mask, and of the overlay
area inside it).
"""
import argparse
import json
import os
import subprocess
import tempfile

import numpy as np


def read_y4m(path, limit=0):
    with open(path, "rb") as f:
        header = f.readline().decode().split()
        w = int(next(x[1:] for x in header if x.startswith("W")))
        h = int(next(x[1:] for x in header if x.startswith("H")))
        size = w * h * 3 // 2
        out = []
        while not limit or len(out) < limit:
            if not f.readline():
                break
            data = f.read(size)
            if len(data) < size:
                break
            out.append(np.frombuffer(data, np.uint8)[:w * h].reshape(h, w))
        return w, h, out


def psnr(a, b, mask=None):
    d = (a.astype(np.float32) - b.astype(np.float32)) ** 2
    mse = d[mask].mean() if mask is not None else d.mean()
    return 99.0 if mse == 0 else 10 * np.log10(255 * 255 / mse)


def encode(src, dst, frames, rate=None, crf=None):
    x264 = ["-c:v", "libx264", "-preset", "veryfast", "-tune", "zerolatency", "-bf", "0", "-g", "50", "-profile:v", "main", "-pix_fmt", "yuv420p"]
    if crf is not None:
        x264 += ["-crf", str(crf)]
    else:
        x264 += ["-b:v", f"{rate}k", "-maxrate", f"{rate}k", "-bufsize", f"{rate // 2}k"]
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-i", src, "-frames:v", str(frames)] + x264 + [dst], check=True)
    probe = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=bit_rate,duration", "-of", "json", dst], capture_output=True, text=True, check=True)
    return json.loads(probe.stdout)["format"]


def decode(src, dst):
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-i", src, "-f", "yuv4mpegpipe", "-pix_fmt", "yuv420p", dst], check=True)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--burned", required=True)
    p.add_argument("--burned-first", type=int, required=True)
    p.add_argument("--mosaic", required=True)
    p.add_argument("--mosaic-first", type=int, required=True)
    p.add_argument("--bitrates", default="1000,2000,4000,6000")
    p.add_argument("--crf", type=int, default=23)
    p.add_argument("--frames", type=int, default=250)
    p.add_argument("--out", default="")
    a = p.parse_args()
    w, h, burned = read_y4m(a.burned, a.frames)
    _, _, mosaic = read_y4m(a.mosaic, a.frames)
    # Overlay mask: luma differs by more than 8 between frames of the same index mod 100.
    mask = np.zeros((h, w), bool)
    by_phase = {(a.mosaic_first + k) % 100: f for k, f in enumerate(mosaic)}
    pairs = 0
    for k, f in enumerate(burned):
        other = by_phase.get((a.burned_first + k) % 100)
        if other is not None:
            mask |= np.abs(f.astype(int) - other.astype(int)) > 8
            pairs += 1
    # Grow by 2 px: the encoder smears edges.
    grown = mask.copy()
    for dy in (-2, -1, 1, 2):
        grown |= np.roll(mask, dy, 0)
    for dx in (-2, -1, 1, 2):
        grown |= np.roll(grown, dx, 1)
    mask = grown
    result = {"size": [w, h], "frames": a.frames, "aligned_pairs": pairs, "overlay_area_pct": round(100 * mask.mean(), 1), "runs": []}
    with tempfile.TemporaryDirectory() as tmp:
        for name, path, frames in (("burned", a.burned, burned), ("mosaic", a.mosaic, mosaic)):
            fmt = encode(path, os.path.join(tmp, "crf.mp4"), a.frames, crf=a.crf)
            result["runs"].append({"mode": name, "crf": a.crf, "kbps": round(int(fmt["bit_rate"]) / 1000)})
            for rate in (int(r) for r in a.bitrates.split(",")):
                mp4 = os.path.join(tmp, f"{name}-{rate}.mp4")
                fmt = encode(path, mp4, a.frames, rate=rate)
                dec = os.path.join(tmp, "dec.y4m")
                decode(mp4, dec)
                _, _, out = read_y4m(dec, a.frames)
                n = min(len(out), len(frames))
                whole = np.mean([psnr(frames[k], out[k]) for k in range(n)])
                video = np.mean([psnr(frames[k], out[k], ~mask) for k in range(n)])
                over = np.mean([psnr(frames[k], out[k], mask) for k in range(n)])
                result["runs"].append({"mode": name, "target_kbps": rate, "kbps": round(int(fmt["bit_rate"]) / 1000), "psnr_y": round(float(whole), 2),
                                       "psnr_y_video_area": round(float(video), 2), "psnr_y_overlay_area": round(float(over), 2)})
                if rate == 2000:
                    os.makedirs(os.path.dirname(a.out) or ".", exist_ok=True)
                    keep = (a.out or "q.json").replace(".json", f"-{name}-{rate}k.mp4")
                    subprocess.run(["cp", mp4, keep], check=True)
    print(json.dumps(result))
    if a.out:
        json.dump(result, open(a.out, "w"))


if __name__ == "__main__":
    main()
