# Browser-drawn overlays for browser multiviews

Experiment, 2026-11-29. Branch `exp/browser-overlays` (from `main` 56a6bbb, 1.4.6) and
`exp/browser-overlays-cpu` (the same experiment on top of the CPU-backend work
`cpu-compose-perf` 79296e1, §2a).
How to run it: [experiments/browser-overlays/README.md](../experiments/browser-overlays/README.md).
Raw numbers: `experiments/browser-overlays/results/`.

**Implemented** in 1.5.0-lm (branch `livemotion`): the head option, the per-head feed and the
tally and layout calls of §7 are SPECIFICATION §6.5; `MV_MOSAIC_ONLY` and `/api/v1/feed` below
are the experiment's and are gone.

**Question.** A multiview watched in a browser can have its overlays (borders, UMDs,
tally, meters, alarms, clocks) burned into the picture by the multiviewer, or the head can
render only the video tiles ("mosaic-only") and the browser draws the rest from a metadata
feed. Which is cheaper and better, and what does it cost in sync and complexity?

**Answer.** Mosaic-only is cheaper on the server, much cheaper in bitrate, and looks better
at every window size. It is in sync **only if the browser aligns the overlay to the picture
by grain index**; we did that with the RTP timestamp, and it removed every wrong frame we
could measure. Without alignment the overlay runs 1–3 frames ahead of the picture (tally,
layout switch) and the meters 3–4 frames ahead. Recommendation in §7.

With the CPU-backend work (§2a) compose is 3–4× cheaper, but live meters keep the overlay
thread as busy as before: at 1080p the overlay is now **about 60 % of a head's cost**, and
mosaic-only cuts the process from 1.6–2.1 to 1.1–1.4 cores (−29 to −35 %).

## 1. Setup

| | |
| --- | --- |
| Host | Infomaniak `a16-ram32-disk80-perf1`, 16 vCPU AMD EPYC Genoa, 32 GB, **no GPU**, Ubuntu 24.04 (temporary VM `tmp-mv-browser-overlay-20261129`, deleted after the runs) |
| Multiviewer | this branch, CPU backend, one head, built without nmos-cpp (`NMOS_ENABLE=false`, routes from `routes.json`), `MV_PREVIEW_FPS=1` (JPEG preview can't be off; same in both modes) |
| Inputs | 16 × 1080p50 v210 from `mxl-mv-testsrc` (one process), each with 8 channels of float32 audio; inputs 13–16 silent |
| Layouts | `exp-2x2`, `exp-3x3` (tile 9 a clock), `exp-4x4`, `exp-2+8`: the presets with **8 meter channels per tile**, UMD text from TSL |
| Head formats | 1920×1080p50 and 960×540p50 |
| Encoder | GStreamer `x264enc` veryfast, zerolatency, no B-frames, GOP 50, constrained baseline (as the stack's preview service would: lm-mxl-stack `docs/webrtc.md` §9), 6 Mbit/s at 1080p, 2 Mbit/s at 540p |
| WebRTC | GStreamer `webrtcbin` per viewer, RTP passed through unchanged; signalling is an experiment-only server offer (not WHEP) |
| Browser | Chrome 158 headless with `--disable-gpu` on the VM; Chrome 152 headless, no GPU, on another 16-vCPU VM over the Internet ("remote") |

§2–§6 were measured on upstream `main`. §2a repeats the server CPU on top of the
CPU-backend work (`cpu-compose-perf`), on a second VM of the same flavour, with `main`
measured again next to it. Encoder, browser and sync results do not depend on the backend
(the branch's output is byte-identical to 1.4.6); the burned-in sync was checked again.

## 2. Server CPU per head

`measure.py`, 20 s after 5 s settle, % of one core. "Compose" is the head thread with its
tile workers (they inherit its name). "Overlay" is the overlay thread (`MV_OVERLAY_HZ=25`).
The readers (16 × 1080p50 copies, 165–190 %) and audio threads (~18 %) are the same in both
modes and left out; they also carry most of the run-to-run noise in the process total.

### 1920×1080p50 head

| Layout | Burned-in: compose + overlay | Mosaic-only: compose | Saved | Compose time burned → mosaic | Late frames / 1000, burned → mosaic |
| --- | --- | --- | --- | --- | --- |
| 2x2 | 170 + 39 = **209 %** | **155 %** | 54 % | 16.7 → 13.5 ms | 108 → 8 |
| 3x3 + clock | 189 + 46 = **235 %** | **177 %** | 58 % | 15.5 → 12.4 ms | 94 → 17 |
| 4x4 | 226 + 60 = **286 %** | **212 %** | 74 % | 17.8 → 13.3 ms | 270 (+26 missed) → 36 |
| 2+8 | 200 + 49 = **249 %** | **187 %** | 62 % | 16.9 → 13.9 ms | 136 → 39 |

### 960×540p50 head (same 1080p inputs)

| Layout | Burned-in: compose + overlay | Mosaic-only: compose | Saved | Compose time | Late |
| --- | --- | --- | --- | --- | --- |
| 2x2 | 63 + 9 = **72 %** | **62 %** | 10 % | 6.4 → 5.8 ms | 0 → 0 |
| 3x3 + clock | 69 + 12 = **80 %** | **64 %** | 16 % | 6.2 → 5.3 ms | 0 → 0 |
| 4x4 | 89 + 14 = **103 %** | **82 %** | 21 % | 6.7 → 5.5 ms | 0 → 0 |
| 2+8 | 77 + 12 = **89 %** | **71 %** | 18 % | 6.5 → 5.4 ms | 0 → 0 |

- The overlay costs twice: the overlay thread draws 16 tiles × 8 meters with Blend2D (39–60 %
  of a core at 1080p, 9–14 % at 540p), and the compose thread blends it (3–4.5 ms per 1080p
  frame on the CPU backend, ~1 ms at 540p).
- The CPU backend on `main` does not hold 16 × 1080p50 → 1080p50 here in either mode; it is
  much closer without the overlay (late frames 8–39 instead of 94–296 per 1000).
- On the CUDA backend the blend is ~0.16 ms on the GPU (upstream performance.md), but the
  **overlay drawing is still CPU** (Blend2D on the overlay thread) plus its upload: the
  39–60 % at 1080p is saved there too. Not measured on a GPU here.

## 2a. Server CPU with the CPU-backend work (`cpu-compose-perf`)

Second VM (`tmp-mv-browser-overlay-20261129-cpu`, same flavour), the same inputs, layouts
and settings. Two builds: **base** = `main` + this experiment (`exp/browser-overlays`),
**cpu** = `cpu-compose-perf` 79296e1 + this experiment (`exp/browser-overlays-cpu`).
Interleaved: each case ran on base burned, base mosaic, cpu burned, cpu mosaic in turn, so
host drift hits them alike. "Compose" now includes the tile workers (`mv-tile*`), named
separately on the cpu build.

### 1920×1080p50 head

| Layout | base burned (compose + overlay) | base mosaic | cpu burned (compose + overlay) | cpu mosaic | Saved on cpu | Overlay share of the cpu head |
| --- | --- | --- | --- | --- | --- | --- |
| 2x2 | 171 + 38 = 209 % | 154 % | 32 + 37 = **68 %** | **25 %** | 43 % | 63 % |
| 3x3 + clock | 183 + 48 = 231 % | 167 % | 42 + 46 = **87 %** | **33 %** | 54 % | 62 % |
| 4x4 | 226 + 60 = 286 % | 209 % | 66 + 57 = **123 %** | **52 %** | 71 % | 58 % |
| 2+8 | 192 + 46 = 238 % | 178 % | 46 + 46 = **92 %** | **37 %** | 55 % | 60 % |

| Process total (readers, audio, feed, all) | 2x2 | 3x3 | 4x4 | 2+8 |
| --- | --- | --- | --- | --- |
| base burned → mosaic | 389 → 349 % | 400 → 353 % | 455 → 401 % | 404 → 364 % |
| cpu burned → mosaic | **155 → 111 %** | **175 → 121 %** | **215 → 139 %** | **177 → 123 %** |

Late frames per 1000: base burned 10–43 (plus 3 missed in 2+8), base mosaic 0, cpu 0 in
every case. Compose time on cpu: 2x2 6.2 → 5.0 ms, 3x3 8.2 → 6.5, 2+8 9.0 → 7.3; 4x4
7.1 → 10.3 ms, because the burned-in head had switched to two strips (it crossed the 70 %
threshold) and the mosaic-only head stayed on one thread: less CPU, longer wall time, no
late frame.

### 960×540p50 head

| Layout | base burned | base mosaic | cpu burned | cpu mosaic | Saved on cpu |
| --- | --- | --- | --- | --- | --- |
| 2x2 | 63 + 9 = 72 % | 60 % | 19 + 10 = **29 %** | **16 %** | 12 % |
| 3x3 + clock | 70 + 11 = 81 % | 63 % | 23 + 11 = **35 %** | **21 %** | 14 % |
| 4x4 | 87 + 14 = 101 % | 86 % | 31 + 10 = **41 %** | **27 %** | 15 % |
| 2+8 | 76 + 11 = 87 % | 74 % | 26 + 11 = **37 %** | **21 %** | 16 % |

### Why the overlay is still expensive: the meters

`cpu-compose-perf` skips the overlay redraw while its tiles are unchanged; its own lab run
(test-player inputs without moving meters) measured the overlay thread under 1 % per head.
With 8 live meters per tile something changes on every 25 Hz tick:

| 1080p, 4x4, burned-in | Overlay thread | Compose |
| --- | --- | --- |
| base, 8 meters per tile | 58 % | 221 % |
| base, no meters (`exp-4x4-nometers`) | 32 % | 210 % |
| cpu, 8 meters per tile | **58 %** | 64 % |
| cpu, no meters | **14 %** | 61 % |

So the skip helps the overlay only when meters are off or silent; with meters the overlay
thread costs as much as the whole compose. Mosaic-only removes it whatever the content.

Readers: 150–180 % of a core on base, 66–74 % on cpu (grains read in place); the same in
both modes.

### Burned-in sync on the cpu build

Same method as §5 (raw capture of 1000 grains while tally and layouts change):

| | base (§5) | cpu |
| --- | --- | --- |
| Stale overlay after a layout switch | 0–1 frame (2 of 4 switches) | 0–2 frames (2 of 4 switches had 2) |
| Tally after the grain it applies to | 1–4 frames, median 3 | 1–4 frames, median 3 (one 15-frame outlier at the start of the run) |
| Meter rise after the flash | +1 frame | 0 frames (9 of 10), 2 once |

The browser-aligned overlay (§5) stays at 0 wrong frames whatever the backend: it depends on
the feed's stamps, not on when the overlay thread runs.

### Metadata feed (server)

| | 2x2 | 3x3 | 4x4 | 2+8 |
| --- | --- | --- | --- | --- |
| Feed thread CPU (binary meters) | 0.5 % | 0.6 % | 0.6 % | 0.6 % |
| Bytes/s (binary meters, 8 ch per tile) | 12 KB | 23 KB | **44 KB (0.35 Mbit/s)** | 28 KB |

4x4, 1080p, mosaic-only: feed off 0 %, JSON meters 1.0 % and 133 KB/s, binary meters 0.6 %
and 44 KB/s. Message rate: meters 50/s (one per output frame), state 1/s (refresh) plus one
per tally or label change, layout one per switch (9–15 KB of JSON, the full layout document).
The feed is noise next to the video: 44 KB/s against 6 Mbit/s.

## 3. Encoder

Same head, layout `exp-4x4`, tally on inputs 1 (red) and 2 (green), 250 frames of each
mode captured raw (y4m) and encoded with libx264 as the preview would. The two captures
are aligned by grain index (the test source repeats every 100 grains), so the pixels where
they differ are exactly the overlay: **42 % of the 1080p frame** (53 % with a 2-pixel margin
for the encoder's smear), because 8 meter channels with their scale take a third of each tile.

### Bitrate at equal quality (x264 CRF 23)

| Head | Burned-in | Mosaic-only | Ratio |
| --- | --- | --- | --- |
| 1920×1080p50 | **1856 kbit/s** | **681 kbit/s** | 2.7 × |
| 960×540p50 | **773 kbit/s** | **378 kbit/s** | 2.0 × |

### Quality at equal bitrate (PSNR-Y, dB)

| Head, target | Burned-in: whole / video area / overlay area | Mosaic-only: whole / video area |
| --- | --- | --- |
| 1080p, 1 Mbit/s | 31.4 / 36.2 / **29.3** | 51.0 / 50.5 |
| 1080p, 2 Mbit/s | 40.3 / 46.2 / **38.1** | 61.3 / 60.7 (used 1.0 Mbit/s) |
| 1080p, 4 Mbit/s | 49.2 / 52.4 / 47.6 | 76.0 / 75.3 (used 1.2 Mbit/s) |
| 540p, 0.5 Mbit/s | 33.6 / 39.0 / **31.1** | 49.2 / 49.6 |
| 540p, 1 Mbit/s | 42.2 / 47.7 / 39.7 | 58.0 / 58.4 |

### Encoder CPU (x264 veryfast, GStreamer, 20 s)

| Head | Burned-in | Mosaic-only |
| --- | --- | --- |
| 1080p50 at 6 Mbit/s | 95 % | 76 % |
| 540p50 at 2 Mbit/s | 32 % | 27 % |

- The meters change every frame, so the encoder spends bits on them on every frame; the
  overlay area is always the worst-coded part (2–8 dB below the video area at the same
  bitrate) and it is where the operator reads text.
- Caveat: the test tiles are flat colours with bars and a moving box, so the mosaic-only
  bitrates are far below real camera pictures. Read the overlay as an **additive cost of
  about 1.2 Mbit/s at 1080p (0.4 Mbit/s at 540p) at CRF 23** for a 4x4 with 8 meters per tile,
  and as 20 % more encoder CPU. With real pictures the ratio is smaller; the absolute cost
  and the poorer text stay.

## 4. Browser

Layout `exp-4x4`, 16 tiles × 8 channels (PPM, peak hold, zones, dB scale), UMD with lamps,
tally borders, alarms, format captions; canvas 2D at device pixels, redrawn on every
presented video frame (`requestVideoFrameCallback`). CPU of the whole Chrome process tree,
20 s; "video only" is the same page with `?overlay=0`.

| Chrome (headless, GPU off) | Window | Video only | Video + overlay | Overlay cost | JS draw per frame (mean / p95) |
| --- | --- | --- | --- | --- | --- |
| On the VM | 1920×1080 | 46 % | 70 % | **+25 %** | 0.51 / 0.7 ms |
| On the VM | 640×360 | 50 % | 61 % | **+11 %** | 0.56 / 0.8 ms |
| Remote, over the Internet | 1920×1080 | 59 % | 90 % | **+32 %** | 0.43 / 0.6 ms |
| Remote, over the Internet | 640×360 | 41 % | 48 % | **+7 %** | 0.41 / 0.6 ms |

- Burned-in video only on the VM: 50 % (1920×1080), 53 % (640×360): decoding is the same.
- Without a GPU, Chrome presented 37–40 of the 50 frames per second in every case (software
  decode of 1080p50; the overlay did not change it). So the overlay was drawn ~39 times a
  second, not 50.
- This is the worst case: software raster of a full-window canvas. With GPU compositing the
  raster moves to the GPU; not measured here. A UI that shows many small multiview widgets
  should draw them in one canvas per page, or reduce meter redraws to 25 Hz.

## 5. Sync

### How the browser aligns

`mxl-mv-encode` sets the RTP payloader's timestamp offset so that the **RTP timestamp of a
picture is its grain index × 90000/rate (mod 2³²)**; WebRTC carries it unchanged and Chrome
gives it back per painted frame (`requestVideoFrameCallback` → `metadata.rtpTimestamp`). The
page turns it into the grain index (near the newest index the feed has sent) and draws, for
that grain:

- the layout whose first grain is ≤ the index (versioned layouts: the old geometry is held
  until the first picture of the new layout is painted);
- the label/tally state stamped ≤ the index;
- the meters whose audio time is ≤ the picture's time − `MV_INPUT_OFFSET_GRAINS` (a picture
  of grain N shows inputs from N − 2; the meters at compose N have heard audio up to N).

The mapping was checked against the picture itself: the page sampled each painted frame
and found which layout's tiles show their inputs' colours. It matched the index's layout in
1661/1661, 1733/1733 and 1692/1693 frames.

### Results

Layout switch every 4 s, tally change every 1.5 s, 40 s per run. Burned-in measured from a
raw capture of the head (exact, every grain); browser runs from the page's per-frame log.
"Frames" are 20 ms grains.

| | Wrong borders after a layout switch | Tally vs its picture | Meter vs picture (input 1 flash → channel 1 above −12 dBFS) |
| --- | --- | --- | --- |
| **Burned-in** (raw capture) | picture switches on the stamped grain; overlay stale for **0–1 frame** (2 of 4 switches) | border appears **1–4 frames (median 3) after** the grain the change applies to | **+1 frame** (10 of 10 flashes: 0–1) |
| **Browser, aligned** (VM) | **0** frames over 11 switches | **0** wrong frames over 38 changes | **+1 frame** (0–2) |
| **Browser, aligned** (remote) | **0** over 11 switches | **0** over 42 changes | **+1 frame** (0–2) |
| Browser, aligned, no layout hold (VM) | 9 frames over 11 switches | 0 | +1 |
| Browser, unaligned (VM) | 17 frames over 11 switches | 32 wrong frames over 42 changes, drawn ~2 frames early | **−4 frames** (meters before the picture) |
| Browser, unaligned (remote) | 21 over 22 switches | 37 over 79 changes, ~1 frame early | **−3 frames** |

- How early the feed is: tally and layout messages arrived a median 29–56 ms before their
  picture was painted (max 0.3–1 s, after a stall). The picture trailed the newest feed index
  by a median of 1–2 grains on both paths: x264 zerolatency without B-frames and Chrome's
  small jitter buffer. A browser with a larger jitter buffer, a bad network or a
  B-frame encoder would make the unaligned error larger; aligned stays at 0.
- The unaligned counts are a lower bound: Chrome painted only ~38 of 50 frames per second
  here, so some wrong frames were never painted.
- Burned-in tally lags because the overlay thread redraws at 25 Hz after TSL arrives. The
  browser draws the tally on the grain the multiviewer applied it to, i.e. 40–80 ms sooner
  relative to the picture than burned-in.
- Meters: burned-in and aligned are both one frame behind the flash (PPM attack plus the
  read point). Unaligned meters lead the picture by `MV_INPUT_OFFSET_GRAINS` plus the
  transport delay.
- One unaligned run on the VM showed no wrong frames at all (the page behaved as if it was
  aligned); I could not reproduce it and left it out. The rerun is the table row.

## 6. Readability

Same moment, 4x4, tally on CAM 1 (red) and CAM 2 (green). Burned-in at 6 Mbit/s in the
browser vs mosaic-only with the browser's overlay:

| Burned-in (1080p head, 6 Mbit/s) | Mosaic-only + browser overlay |
| --- | --- |
| ![burned-in](img/browser-overlays/burned-1080.png) | ![mosaic-only](img/browser-overlays/mosaic-1080.png) |

Tile 1, 2× enlarged: burned-in at 2 Mbit/s, burned-in at 6 Mbit/s, browser-drawn:

![burned 2 Mbit/s](img/browser-overlays/crop-burned-2mbit.png)
![burned 6 Mbit/s](img/browser-overlays/crop-burned-6mbit.png)
![browser](img/browser-overlays/crop-mosaic-browser.png)

At a 640×360 window (a widget on an operator screen):

| Burned-in, scaled down | Browser-drawn at window size |
| --- | --- |
| ![burned 640](img/browser-overlays/burned-640.png) | ![browser 640](img/browser-overlays/mosaic-640.png) |

Burned-in text is scaled with the picture: at 640×360 the format captions and dB scale are
unreadable and the UMDs blur. Browser text is rasterised at the display's pixels, and the
page can drop what does not fit (here the dB scale below 9 px). The video under the overlay:
[mosaic-1080-video-only.png](img/browser-overlays/mosaic-1080-video-only.png).

## 7. Recommendation

**Use mosaic-only heads for multiviews that are only watched in browsers. Keep burned-in
heads for SDI/HDMI monitors.** A multiview that is on an SDI monitor *and* in a browser
keeps one burned-in head; the browser then shows its picture without drawing (one more head
for a second, mosaic-only rendering is not worth it).

Why: per 1080p head with 16 tiles × 8 meters it saves 0.5–0.75 of a CPU core on the server
on `main` and 0.4–0.7 with the CPU-backend work, where that is ~60 % of the head and 29–35 %
of the whole process (overlay thread + blend; 0.1–0.2 at 540p), 1–4 ms of compose per frame,
20 % of the encoder and ~1.2 Mbit/s at equal quality; text and meters are sharp at any size
and per-viewer choices (show RMS, hide scale, highlight a tile) need no server work. The cost
moves to the viewer: +7–32 % of a core in Chrome without a GPU.

Conditions:

1. **Alignment is required, not optional.** The preview service must stamp pictures with the
   grain index in a way the browser can read back. Unaligned drawing is visibly wrong at every
   layout switch and tally change and puts meters 60–80 ms ahead of the picture.
2. **Versioned layouts**: the feed sends each layout with the first grain composed with it; the
   page keeps the old geometry until that grain is painted.
3. Alarms, slates ("NO SIGNAL") and clocks must come over the feed too (the mosaic-only head
   draws none of them; a lost input is a black tile).

What the stack needs:

| Piece | Owner | What |
| --- | --- | --- |
| Head option `overlay: burned \| none` | multiviewer (fork: `MV_OUT<h>_MOSAIC_ONLY`, better runtime per head in `PUT /api/v1/outputs/{h}`) | Orchestrator sets `none` when no output (SDI/HDMI/recorder) uses the multiview's Source |
| Feed `/api/v1/outputs/{h}/feed` (this branch: `/api/v1/feed`, all heads) | multiviewer | WebSocket per head: `layout` (version, first grain, tile rects in head pixels, the layout document), `state` (labels, tally LH/RH/text, slates, alarms, format; on change + 1 s refresh), binary `meters` (PPM, hold, RMS per channel, 50 Hz, stamped with grain index and audio TAI). ~44 KB/s for 16 × 8 channels |
| RTP timestamps from grains | `lm-mxl-preview` | RTP timestamp = grain index × 90000/rate (mod 2³²), from the `mxlsrc` grain timestamps; str0m lets us set it. Add the stream's rate and the rule to the WHEP answer or the feed, so the page can map `rtpTimestamp` → grain |
| Feed proxy | orchestrator | `wss://<fqdn>/multiview/<id>/feed` behind the session, to the head the multiview is placed on; re-points when the multiview moves to another head or instance |
| Tally and labels | orchestrator → multiviewer (TSL 5.0 as today, or REST) | They go **through the multiviewer**, not directly to the widget: only the multiviewer knows the grain a change applied to, and SDI heads need it anyway |
| `<lm-multiview>` widget | UI | `<lm-preview>` plus the canvas overlay, `requestVideoFrameCallback` alignment, layout hold; one canvas per widget; draws meters at the video's frame rate (≤ 50 Hz) |

Not answered here: GPU hosts (CUDA backend, Chrome with GPU), Safari/Firefox
(`requestVideoFrameCallback` exists in both; `rtpTimestamp` in the metadata is Chrome-only, so
they would need another carrier, e.g. the grain index in an RTP header extension read with
encoded transforms, or SEI), and several widgets on one page.

## 8. Method notes

- CPU: `/proc/<pid>/task/*/stat` over 20 s per case; compose time and late/missed from
  `/metrics`. One run per case.
- Burned-in sync: 1000 consecutive grains captured raw (no grain skipped) while the scenario
  ran, plus the feed log; per grain: which layout the tiles show, whether that layout's UMD
  bands are drawn, tally border colour, input 1 flash and amber pixels in its meter area.
- Browser sync: per painted frame the page logged the grain index (from `rtpTimestamp`),
  what it drew and what the picture showed (192×108 sample of the video).
- Encoder: libx264 (ffmpeg) with the preview's settings on the same 250 raw frames per mode.
- Temporary VMs: `tmp-mv-browser-overlay-20261129` 16:35–17:54 UTC and
  `tmp-mv-browser-overlay-20261129-cpu` 18:48–19:19 UTC, both deleted with their security
  groups.
- §2a: `bench_ab.sh` (interleaved A/B), `bench_meters.sh`, `sync_burned.sh`; raw numbers in
  `results/vm-cpu/`.
