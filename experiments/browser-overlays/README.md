# Experiment: browser-drawn multiview overlays

> Implemented in 1.5.0-lm (branch `livemotion`, SPECIFICATION §6.5): the feed is now per head at
> `/api/v1/outputs/{h}/feed` and the mode is `MV_OVERLAY` / `PUT /api/v1/outputs/{h}`; the scripts
> here use the experiment's `/api/v1/feed` and `MV_MOSAIC_ONLY` and run against the experiment branches.
> `scenario.py` sends labels and tally over TSL, which 1.5.1-lm.6 no longer receives (tally from the
> stack over IS-07 or `PUT /api/v1/tally`, labels in the layout).

Branch `exp/browser-overlays` (from `main` at `56a6bbb`, 1.4.6), and `exp/browser-overlays-cpu` (the same on top of `cpu-compose-perf` 79296e1). Experiment grade: not for
release, not upstream. Results and the recommendation are in
[docs/browser-overlays.md](../../docs/browser-overlays.md).

The question: should a multiview that is watched in a browser have its overlays (tile
borders, UMDs, tally, meters, alarms, clocks) burned into the picture, or should the
multiviewer send only the tiles and the browser draw the rest from a metadata feed?

## What is in the branch

Multiviewer (`src/`):

| Change | Where |
| --- | --- |
| `MV_MOSAIC_ONLY=1` (every head) or `=2,3` (a list), `MV_OUT<h>_MOSAIC_ONLY=1\|0`: the head composes only the tiles; no overlay blend and no overlay thread. Other heads (SDI) keep their burned-in overlay | `src/mxlio/engine.cpp` (`mosaicOnly`, `Engine::start`) |
| Metadata feed, WebSocket `GET /api/v1/feed`: layout (versioned, stamped with the first grain composed with it), labels/tally/slates/alarms per input (on change, refresh 1 s), meters per input and channel (PPM, hold, RMS) every frame, all stamped with the output grain index and its TAI time. `MV_FEED=0` off, `MV_FEED_METERS=bin\|json`, `MV_FEED_METER_HZ` (default 50) | `feedMain()` and helpers in `src/mxlio/engine.cpp`; route in `src/main.cpp` |
| WebSocket channels (the feed is not mixed into `/api/v1/events`), a welcome message, frames over 64 KiB | `src/ops/httpserver.*` |
| Thread names (`mv-head<h>`, `mv-ovl<h>`, `mv-feed`, `mv-rd<n>`, `mv-au<n>`) for per-thread CPU | `src/mxlio/engine.cpp` |

Feed messages (all carry `h` head, `i` grain index, `ptp` TAI ns of that grain):

```text
{"t":"layout","v":3,"i":…,"name":"exp-4x4","w":1920,"hgt":1080,"rate":[50,1],"offset_grains":2,
 "mosaic_only":true,"tai_minus_utc_ns":0,"px":[{"id":"t1","rect":[x,y,w,h],"pic":[…],"font":28},…],
 "layout":{…the book's layout document…}}
{"t":"state","v":3,"i":…,"changed":true,"inputs":[{"n":1,"text":"CAM 1","tally":1,"lh":0,"rh":1,"tt":0,
 "slate":"","fmt":"1080p50","audio":"running","ch":8,"alarms":["silence"]},…]}
binary meters: 'M', head u8, layout version u16, index u64, ptp u64, audio TAI u64, count u8,
 per input: input u8, first channel u8, channels u8, per channel ppm/hold/rms i16 in 1/100 dBFS
```

Tools (`experiments/browser-overlays/`):

| File | What |
| --- | --- |
| `tools/testsrc.cpp` → `mxl-mv-testsrc` | 16 inputs in one process: a colour per input, grey bars, fine lines, a moving box; 8 channels of tone at different levels (inputs 13–16 and the last channel silent); input 1 flashes white every 2 s with a 100 ms −3 dBFS burst on channels 1–2 at the same TAI time |
| `tools/encode.cpp` → `mxl-mv-encode` | reads a head's MXL flow and pushes each grain into a GStreamer pipeline (`appsrc name=src`); sets `rtph264pay name=pay` so that **RTP timestamp = grain index × 90000/rate mod 2³²**. Also used for raw y4m captures |
| `serve.py` | WebRTC out of the RTP stream (GStreamer `webrtcbin`, one per viewer off a tee; server offers, page answers) and the client page on :8080 |
| `client/` | the page: `<video>` plus a canvas scaled to the displayed video; `requestVideoFrameCallback` gives `rtpTimestamp` → grain index → the layout, state and meters of that grain. `?align=0` draws the newest feed message instead, `?hold=0` takes the newest layout but aligns the rest, `?overlay=0` draws nothing, `?probe=1` samples the picture for the sync checks, `?hud=1` |
| `scenario.py` | installs `exp-2x2`, `exp-3x3` (tile 9 a clock), `exp-4x4`, `exp-2+8` with 8 meter channels per tile and UMDs from TSL; TSL labels and tally; scripted tally (every 1.5 s) and layout switches (every 4 s); feed logger |
| `measure.py` | CPU per thread group from `/proc` and counters from `/metrics` |
| `browser.py` | starts Chrome headless (GPU off), reads CPU of its process tree, draw time and the per-frame sync log |
| `analyze_raw.py`, `analyze_browser.py`, `video_quality.py` | burned-in sync from a raw capture, browser sync from the page log, x264 bitrate/PSNR on burned-in vs mosaic captures |
| `bench_cpu.sh`, `bench_video.sh`, `bench_browser.sh`, `bench_encoder.sh`, `sync_runs.sh` | the runs behind the tables |
| `results/` | the raw numbers (`vm/`: on the test VM; `remote-chrome/`: Chrome on another host over the Internet) |

## Running it

On an Ubuntu 24.04 host with MXL built (see `docker/Dockerfile` for the pin):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DMV_WITH_NMOS=OFF \
  -DCMAKE_PREFIX_PATH="$HOME/mxl-install;$HOME/mxl/build/vcpkg_installed/x64-linux"
cmake --build build
cmake -S experiments/browser-overlays/tools -B build-tools -G Ninja -DCMAKE_PREFIX_PATH=…  # needs libgstreamer*-dev
# apt: gstreamer1.0-{plugins-base,good,bad,ugly,nice} python3-gi gir1.2-gst-plugins-bad-1.0 ffmpeg google-chrome
```

The scripts expect `mv.sh` copied to `~/mv.sh` (`~/mv.sh <burned|mosaic> [format]` starts the multiviewer with routes from
`~/mvstate/routes.json`, `NMOS_ENABLE=false`, CPU backend, one head, `WEB_PORT=8110`) and
the test source on `/dev/shm/mxl/src` (`setup.sh` creates the domain and `routes.json`; `provision.sh` installed the VM).

Known limits: `serve.py` sometimes stops feeding new viewers after a viewer disappeared
(restart it with `server.sh` between runs); x264 in software; headless Chrome without a GPU
decodes 1080p50 at only ~38–40 fps.
