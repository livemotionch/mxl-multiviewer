# Performance

The targets in `SPECIFICATION.md` §13 have not been measured on an RTX A4000, an L4, or a Precision 3930-class CPU in this tree. CI runs the CPU backend on a small raster (`192x108p50`) and checks pixels, not the 16×1080p50 budget. One lab run on other hardware is recorded below. It misses the targets.

The CUDA compositor is compiled into the container image. Each input grain is uploaded once by its input thread (page-locked MXL memory, own stream) and stays packed on the device; heads scale and blend from it, and the result is written by DMA into the MXL output grain. The overlay thread keeps the overlay on the device and uploads only what changed. `mxl_multiviewer_compose_seconds` is labelled `backend=cuda` or `backend=cpu`; `mxl_multiviewer_compose_gpu_seconds{stage=background|tiles|overlay|pack|download}` is the GPU time of each stage (CUDA events); `mxl_multiviewer_gpu_memory_bytes` is `cudaMemGetInfo` total minus free while CUDA is in use (the whole device, every process on it), sampled at start and then every 30 s by the main thread. `cudaMemGetInfo` is a driver RM control (`NV2080_CTRL_CMD_FB_GET_INFO_V2`) that takes the driver's API and GPU locks, so no head or input thread calls it; in steady state the process issues no other RM control except NVENC's clock correlation every 10 s.

When a hardware run is taken, record:

- GPU, driver, and `MV_BACKEND`
- input count, raster, and rate, and the output raster
- `mxl_multiviewer_compose_seconds` p50/p95
- `mxl_multiviewer_output_frames_late_total` over the run
- input grain origin timestamp versus the output grain index that first showed it

Pass condition: compose time under half a frame (10 ms at 50p) and zero late output frames over one hour, with added latency at most two output frames plus `MV_INPUT_OFFSET_GRAINS`.

## Lab run 2026-10-03: NVIDIA A16, image 1.0.0

Not a target GPU. The A16 is four GA107 GPUs behind one PCIe switch, and each GPU has a PCIe Gen4 x4 link (`nvidia-smi -q`, Link Width 4x). The host is 2× Xeon Gold 6136 (Skylake-SP, 3.0 GHz), driver 595.84, `ghcr.io/leeo86/mxl-multiviewer:1.0.0`, one GPU visible (`device_ids: ["0"]`). Inputs 1–4 are mxl-test-player 1080p50 outputs (SMPTE RP 219 bars with burn-in), inputs 5–16 are `mxl-mv-writer` 1080p50 solids, all routed by IS-05. Each case ran 15 s warm-up and 30 s measured. `late` is `mxl_multiviewer_output_frames_late_total`, `missed` the frames skipped behind the clock.

| Backend | Inputs → output | Layout | Output frames / 1500 | Late | Missed | Compose mean | Compose p50 / p95 bucket | Process CPU | GPU util |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| cuda | 1 → 1080p50 | 1 | 1505 | 0 | 0 | 10.3 ms | ≤ 10 / ≤ 20 ms | 1.0 core | 19 % |
| cuda | 2 → 1080p50 | 2x2 | 1505 | 0 | 0 | 12.7 ms | ≤ 20 / ≤ 20 ms | 1.6 cores | 23 % |
| cuda | 4 → 1080p50 | 2x2 | 1486 | 346 | 20 | 16.1 ms | ≤ 20 / ≤ 40 ms | 2.5 cores | 37 % |
| cuda | 9 → 1080p50 | 3x3 | 930 | 1505 | 575 | 28.1 ms | ≤ 40 / ≤ 40 ms | 4.5 cores | 41 % |
| cuda | 16 → 1080p50 | 4x4 | 581 | 1505 | 924 | 48.0 ms | ≤ 80 / ≤ 80 ms | 8.0 cores | 39 % |
| cuda | 16 → 2160p50 | 4x4 | 316 | 1508 | 1192 | 90.4 ms | > 80 / > 80 ms | 7.9 cores | 27 % |
| cpu | 1 → 1080p50 | 1 | 192 | 1501 | 1309 | 151.4 ms | > 80 / > 80 ms | 1.3 cores | – |
| cpu | 4 → 1080p50 | 2x2 | 501 | 1505 | 1004 | 57.4 ms | ≤ 80 / ≤ 80 ms | 3.9 cores | – |

Result: every §13 case fails on this host. CUDA keeps up to two 1080p50 inputs. Compose time grows by about 2.5 ms per input while the GPU stays below half load, so the limit is on the host side of `cudaComposeFrame`, not in the kernels. The added-latency criterion was not measured because no case passes the compose criterion.

Profile (`perf`, 16 inputs, CUDA):

- 39 % `unpackV210` and 6 % `Frame422::allocate` in the reader threads. Readers unpack every grain on the CPU even with CUDA, and allocate a new 8 MB planar frame and a new packed copy per grain.
- About 32 % `memcpy`/`memset` in libc.
- `upload()` waits for the whole copy stream (`cudaStreamSynchronize`) before it copies a 5.5 MB grain into one of two pinned buffers on the composer thread, so CPU copies and PCIe transfers never overlap. With about 1.5 ms of copy and 0.9 ms of x4 transfer per tile, that is the 2.5 ms per input. The full-frame RGBA overlay (8.3 MB at 1080p) is uploaded the same way on every frame.

Even with full overlap, 16 full-raster uploads (88 MB per output frame) take about 13 ms on an x4 link, which is above the 10 ms budget. Meeting §13 on an A16 needs the upload out of the compose path: upload each input grain once when it arrives (reader threads into pinned staging, per-input device buffers) and compose from frames already on the device. On a x16 Gen4 GPU (A4000, L4) the same transfer is about 3.5 ms, so the current design may pass there; that run is still open.

## Lab run 2026-10-04: NVIDIA A16, GPU input upload

Same host, GPU, inputs and method as the run above; image built from this tree (1.1.0). `mxl-multiviewer:1.0.0` was measured again the same day as the reference. Compose buckets are the histogram's (1, 2, 5, 10, 20, 40, 80 ms). GPU stages are the means of `mxl_multiviewer_compose_gpu_seconds`.

| Image | Inputs → output | Layout | Output frames / 1500 | Late | Missed | Compose mean | Compose p50 / p95 bucket | GPU stages (mean) | Process CPU | GPU util |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1.0.0 | 16 → 1080p50 | 4x4 | 474 | 1503 | 1029 | 60.7 ms | ≤ 80 / ≤ 80 ms | – | 8.0 cores | 27 % |
| 1.0.0 | 4 → 1080p50 | 2x2 | 1382 | 815 | 123 | 18.7 ms | ≤ 20 / ≤ 40 ms | – | 2.7 cores | 32 % |
| this tree | 1 → 1080p50 | 1 | 1506 | 0 | 0 | 3.6 ms | ≤ 5 / ≤ 10 ms | – | 0.6 cores | 18 % |
| this tree | 2 → 1080p50 | 2x2 | 1508 | 0 | 0 | 3.2 ms | ≤ 5 / ≤ 10 ms | – | 0.7 cores | 14 % |
| this tree | 9 → 1080p50 | 3x3 | 1505 | 0 | 0 | 5.1 ms | ≤ 10 / ≤ 10 ms | – | 1.9 cores | 48 % |
| this tree | 16 → 1080p50 | 4x4 | 1505 | 0 | 0 | 2.3 ms | ≤ 5 / ≤ 5 ms | tiles 0.80, overlay 0.16, pack 0.14, download 1.01 ms | 2.2 cores | 77 % |
| this tree | 16 → 2160p50 | 4x4 | 1505 | 0 | 0 | 8.6 ms | ≤ 10 / ≤ 10 ms | tiles 2.94, overlay 0.57, pack 0.54, download 4.01 ms | 3.0 cores | 80 % |

The 1-, 2- and 9-input rows were taken before the overlay moved to the device and include the old overlay upload in compose. GPU utilisation now follows the input count, not the compose work: it is the copy engine taking the input grains (16 × 1080p50 is 4.4 GB/s on this x4 link).

Result: on this host both §13 CUDA cases now meet the compose criterion (under 10 ms at p95) with no late or missed frame in 30 s. The one-hour soak is below. The remaining cost at 2160p is the 22 MB download of each output grain (4 ms on x4); a x16 GPU takes about a quarter of that.

What changed to get there, in the order it was measured:

1. Upload each input grain once in its reader thread, straight from page-locked MXL memory, and compose from device frames: 474 → 1483 frames, compose 60.7 → 8.0 ms, CPU 8.0 → 2.7 cores.
2. Keep the grain packed on the device and decode v210 in the scaler: GPU memory 825 → 563 MiB.
3. Draw the overlay on its own thread and take the preview from the packed output at preview size: the remaining late frames came from overlay drawing and a full CPU unpack for the preview on the output thread (0 late in 60 s).
4. Keep the overlay on the device, uploaded by the overlay thread, only the areas that changed: the overlay stage in compose went from 4.0 ms (waiting behind the input copies) to 0.2 ms at 1080p, and 2160p from 41 % late frames to none.

### One-hour soak, 16 → 2160p50

Same host and inputs, image built from `bd977ad` (this release before the version and documentation changes), 4x4 layout, CUDA backend, 15 s warm-up, then one hour measured with nothing else running on the host:

| Output frames | Late | Missed | Compose mean | p50 / p95 bucket | Process CPU | GPU util | GPU memory |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 180005 (180000 expected) | 0 | 0 | 8.6 ms | ≤ 10 / ≤ 10 ms | 3.5 cores | 80 % | 667 MiB |

This meets the §13 target (zero late frames over one hour) for 2160p on a GPU that is not one of the target GPUs. An earlier soak of the same code overlapped with two container image builds on the host for 25 of its 60 minutes and had 8 late and 6 missed frames.

## Lab run 2026-10-05: CPU backend without a GPU (1.1.2)

Same host, no GPU device in the container (`MV_BACKEND=cpu`), inputs 1–4 from mxl-test-player and 5–16 from the lab writers, 1080p50 output, 4x4 layout, 20 s measured after 15 s warm-up:

| Image | Inputs | Output frames / 1000 | Late | Missed | Compose mean | Process CPU |
| --- | --- | --- | --- | --- | --- | --- |
| 1.1.1 | 4 | 973 | 572 | 32 | 19.0 ms | 3.7 cores |
| 1.1.1 | 16 | 503 | 1006 | 503 | 34.3 ms | 11.7 cores |
| 1.1.2 | 4 | 1006 | 0 | 0 | 8.6 ms | 1.7 cores |
| 1.1.2 | 16 | 1006 | 1 | 0 | 13.3 ms | 5.9 cores |

What the 1.1.1 profile showed and what changed:

1. Every input was unpacked completely into a new 8 MB planar frame per grain (39 % at 16 inputs). Readers now keep a copy of the packed grain from a small buffer pool, and the scaler unpacks only the source lines a tile touches (`scaleV210Into`).
2. The bilinear scaler ran in float with `floor`, clamps and `lroundf` per sample (27–36 %). It now takes the same sample positions with taps computed once per placement and weights in 1/1024 steps (within 1 of the float result, exact on flat areas; unit test against `scaleInto`).
3. The black and freeze alarms read every 32nd pixel of the packed grain with one call per sample (22 % once the unpack was gone, because each sample is a new cache line). They are now taken while the reader copies the grain line by line (`copyV210Scan`, the same samples in the same order).
4. Each tile ran on a new `std::async` thread per frame and allocated its image; a persistent pool (up to 16 workers) renders into reused images.
5. The overlay was converted from RGBA in `double` over the whole canvas on every frame. The overlay thread now converts it once per drawing (`prepareOverlay`), and the compose thread blends only the visible spans with integers (the same samples as `blendStraightRgba`, unit test).

With the CUDA backend (16 → 1080p50) frames and compose time are unchanged (1005 / 1000, 0 late, 2.4 ms) and process CPU went from 2.9 to 1.8 cores, from item 3.

## Lab run 2026-10-10: WebRTC preview (1.4.0)

Same host, one A16 GPU (shared with an mxl-replay container at about 45 % GPU), image built from this branch. Four heads 1080p50 (`MV_OUTPUTS=4`, layouts 2x2, 1, 2x2, 1), inputs 1–4 from mxl-test-player (1080p50), `MV_PREVIEW_FPS=5`, 20 s warm-up, 60 s measured. "Preview step" is `preview_seconds` (the head thread's preview work per picture), "GPU" is `compose_gpu_seconds{stage="preview"}` (tile kernel and its 0.8 MB download, CUDA events, queueing on the shared GPU included), "encode" is `preview_encode_seconds` (copy, encode and send of one 1920×1080 picture on the publisher thread).

| Backend | Mode | Frames per head (3000 expected) | Late per head | Preview step per head | GPU per head | Encode per picture | Publisher thread CPU | Process CPU |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| CUDA | jpeg | 3001–3002 | 0 | 11.4–12.2 ms | – | – | – | 3.64 cores |
| CUDA | webrtc (NVENC) | 3011 | 0 | 1.8–4.4 ms | 1.1–3.7 ms | 11.1 ms (wall) | 19 ms/s (3.9 ms per picture) | 3.88 cores |
| CUDA | webrtc, 25 fps | 1502 / 30 s | 0 | 2.3–4.7 ms | 1.8–4.1 ms | 6.5 ms | 64 ms/s (2.5 ms per picture) | 4.02 cores |
| CPU | jpeg | 2140–2991 | 433–3001 | 8.0–8.4 ms | – | – | – | 8.49 cores |
| CPU | webrtc (x264) | 2137–2985 | 442–3001 | 5.4–5.8 ms | – | 4.1 ms | 15 ms/s (3.1 ms per picture) | 8.78 cores |

- On the CUDA backend the WebRTC preview takes the JPEG encode (about 12 ms of CPU per head and picture, on the head thread) off the heads: what is left there is the tile kernel and the download. NVENC ran one session at 4–5 pictures per second and reported 0–1 % encoder use; the mosaic is 4 Mbit/s CBR.
- The CPU backend is over its budget with four 1080p50 heads in both modes (the `1` layouts compose in 24 ms); WebRTC changes nothing there. A first cut scaled the mosaic tile on the head thread alone (29 ms per picture); it now runs in bands on the head's tile workers.
- With 16 inputs (four from the player, twelve lab writers) and these four heads, neither mode keeps real time on this shared A16 (CUDA compose 30–470 ms per frame in repeated runs; JPEG and WebRTC alike), so the comparison above uses four inputs.
- Headless Edge (from the office network over the VPN) played the stream from the built-in MediaMTX: 1920×1080, `object-view-box` of each `/widget/head?head=<h>` page equal to the tile map, the centre of each region in that head's colour (each head showed a layout of one background colour), and the `<video>` box in the region's aspect, so no other head shows. A page on an origin listed in `WIDGET_FRAME_ANCESTORS` framed the widget and received `widget-ready` and `widget-size`; another origin was refused by the CSP. The tile-editor widget showed the four tiles of a 2x2 head and saved a caption change.
- The built-in MediaMTX came back after `kill -9` (restarts 1) and the stream published again within 2 s.
- The caption strip and the audio bar strip (§6.2, a full-canvas tile of a lab writer, caption at the bottom without overlay, two bars at the right without overlay) sampled the same on the CUDA and the CPU path: picture x 0–1843, y 3–1039; letterbox y 0–2 and 1040–1043; caption strip from y 1044; bar strip from x 1844.

## Lab run 2026-10-10: crop in Edge and Firefox, reconnect (1.4.1)

Same host, GPU 2, image built from this branch, CUDA backend. Four heads, no inputs, each showing a layout of one background colour (red, green, blue, yellow); heads 1–3 1080p50, head 4 640×480p25, so its region is 4:3 (720×540 at 1080, 540). Headless Edge 155 (DevTools protocol) and headless Firefox 140.9 ESR (WebDriver BiDi; it fetched OpenH264 2.6.0 at start, as any installation does) on a Windows client over the VPN opened each head's `/widget/head` page (960×540) and the Preview tab (1600×900) with each head's button.

- The stream played (1920×1080) in all 16 views; no `object-view-box` (`none` in Edge, unknown to Firefox).
- The part of the mosaic each box shows, from the box and the transformed `<video>` rectangles, equals the tile map to 0.1 px in all 16 views.
- Screenshots: inside each box every sampled pixel is nearest to that head's colour; around head 4's 4:3 box in the 16:9 frame there is only black. The outermost 1–2 screen pixels at some box edges are a blend with the neighbouring mosaic pixels (filtering and 4:2:0 chroma at the boundary); 1.4.0's `object-view-box` gave the same pixel values in Edge.
- Own mode: after `kill -9` of the built-in MediaMTX the state was `error` (`rtsp write: Broken pipe`) within 0.5 s, the supervisor started it after 1 s, and the stream was `publishing` again at 1.6 s (`restarts` 1). An open widget page in Edge connected again by itself and played on.
- Shared mode: a separate MediaMTX 1.20.1 stopped for 10 s: `error` (connection refused, retried every 2 s), `publishing` 2 s after it was started again. The widget page (WHEP from that MediaMTX, `PREVIEW_WHEP_URL`) lost the picture and played again.
- `tests/integration/preview.sh` passed in the image (plus python3 and procps, loopback only). With one expected value changed (the own-mode encoder, `restarts`, `mediamtx` in shared mode) it failed at that check each time.

## Lab run 2026-10-13: alarms on the GPU (1.4.2)

8 × 1080p50 inputs (4 test player outputs, moving; 4 flat writers, one black), layout 3x3, CUDA backend on an A16, multiviewer pinned to 8 CPUs of a Xeon Gold 6136, 30 s after 20 s warm-up (`~/mxl-lab/bin/mv2-bench`):

| Image | Process CPU | Reader threads | Output frames, late, missed | Alarms |
| --- | --- | --- | --- | --- |
| 1.4.1 | 204 % of a core | 15–20 % each | 1512 / 0 / 0 | black on the black writer, freeze on the flat ones |
| 1.4.2 | 83 % of a core | 3–4 % each | 1514 / 0 / 0 | the same |

With `MV_CUDA_ALARM_VERIFY=1`: 408 device results compared with the CPU's, all equal. `mxl-mv-cuda-alarm-check` on the A16: 8 of 8 cases equal.


## Lab run 2026-10-16: interlaced inputs (1.4.4)

mxl-test-player 1.2.1 at `1080i25` (interlaced_tff, two outputs: bars and the field-order pattern), routed to inputs 1 and 2 of a 2x2 1920×1080p50 head.

- 1.4.3: SIGSEGV within a second of the route on both backends (gdb: `copyV210Scan` ← `readerMain` on CPU, `copyToDevice` ← `cudaUploadFrame` ← `readerMain` on CUDA).
- 1.4.4, CPU backend (3 CPUs): both inputs `running`, `1080i25`, height 1080, 50 grains (fields) per second, full-height pictures; about 4 late frames per 1000 (compose 15.7 ms with three cores shared with nothing else of the head).
- 1.4.4, CUDA backend (A16): 0 late, 0 missed over 1000 frames, compose 1.8 ms, process 58 % of a core; with `MV_CUDA_ALARM_VERIFY=1` every device alarm result on the woven frames equal to the CPU's (56 of 56). `mxl-mv-cuda-alarm-check`: frame and field-woven uploads equal on every case.
- The player's moving patterns at 1080i underran on its 2–3 lab CPUs (about 17 of 50 fields per second missing); the input then read the 33 fields per second that arrived. Bars ran at 50.

## Lab run 2026-11-29: CPU backend on a GPU-less 16-vCPU EPYC Genoa (Livemotion)

Host: Infomaniak VM `a16-ram32-disk80-perf1` (16 vCPU AMD EPYC Genoa with AVX2 and AVX-512, 32 GB; no NVIDIA driver, so no GPU in any container). mxl-stack's `compose/single-host` example ran next to the bench the whole time, about 6 of the 16 vCPUs busy, its load not controlled. Inputs: one `mxl-test-player:1.3.1` container with 16 outputs at 1080p50 (bars with moving burn-ins, 1 s of history), in a private MXL domain on `/dev/shm`. Routes came from `routes.json`, and `tests/integration/fake_registry.py` stood in for IS-04, so nothing of the running stack saw the bench. Multiviewer: one container per case, `MV_BACKEND=cpu`, everything else at its default (JPEG preview at 5 fps, overlay at 25 Hz, UMD labels over the picture, fit). Each case: 15 s warm-up, then 20 s measured (1000 frames per head). CPU comes from `/proc`, for the process and per thread by name, with counters from `/metrics`. This is the method of lm-mxl-mixer's `tests/measure.py`. "% of a core" is CPU time over wall time. Built with GCC 13, `-O3`, x86-64 baseline; the SIMD level is picked at run time (here `avx2`).

"Before" is 1.4.6 (`3224f51`) built the same way, plus thread names (`mv-in<n>`, `mv-head<n>`, `mv-tile<n>`, `mv-ovl<n>`) and `MV_PREVIEW_FPS=0` (preview off). The stock `ghcr.io/leeo86/mxl-multiviewer:1.4.6` measured the same within noise (4x4 with 16 inputs: 280 % against 286 %, compose 13.5 against 13.9 ms). "After" is this branch. Every output is byte-identical to 1.4.6 (see Accuracy below).

### Where the time went in 1.4.6

`perf` at 999 Hz, one head, 4x4 with 16 inputs (289 % of a core):

| Share | Where | What |
| --- | --- | --- |
| 41 % | 16 reader threads | 28 % in `copyV210Scan`: a copy of every grain plus the black/freeze scan, about 7.5 % of a core per input, **whether a head shows the input or not** |
| 33 % | tile workers (8 per head) | `unpackV210Line` 18 % (whole source lines to planar), `scaleV210Into` 13 % (a tap at a time) |
| 16 % | head thread | `blitTile` 5 %, `blendOverlay` 2.5 %, `packV210` 1.7 %, the 8 MB planar canvas filled and copied every frame |
| 10 % | overlay thread | `renderOverlay` 2.7 %, `prepareOverlay` 3.7 % (8 MB RGBA to YCbCr in `double` at 25 Hz), `llroundf` |

Per-thread CPU in the 1.4.6 matrix (full table below): the readers took 7.5 % of a core per routed input in every layout, the `1` layout with 16 inputs included. An idle 1080p head (4x4, no input) took 72 %: 36 % compose, 32 % overlay.

### What changed, one change at a time

Each step is a commit on the branch. "Subset" runs are the seven cases below; the base, step 6, step 7 and final columns come from one interleaved run (each case on all four builds in turn), so drift on the shared host hits them alike. Steps 1 to 5 were measured in their own runs. % of a core for one head unless noted; 1080p50 throughout.

| Step | Change | `1`, 16 in | 2x2, 4 in | 3x3, 9 in | 4x4, 16 in | 2+8, 16 in | 4 × 4x4, 16 in | 4x4, 0 in |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1.4.6 | | 206 (41 late) | 149 | 218 | 289 (3 late) | 265 (4 late) | 707 (1343 late, 200 missed) | 73 |
| 1 `523a290` | Row compositor: straight into the grain, visible spans only, SSSE3/AVX2 unpack, pack and gather filter, 1:1 tiles copied as words | 154 | 101 | 138 | 245 | 216 | 544 (2 late, 2 missed) | 47 |
| 2 `999d156` | Even ratios: the two source lines added on the packed words, one pass; 2:1 taps without a gather | 146 | 78 | 131 | 206 | 193 | 461 | 45 |
| 3–5 `3e966b1`, `39d84ac`, `4ad512f` | Freeze hash without a division per group; overlay not converted again when the drawing is the same; no copy for hidden inputs | 149 | 79 | 137 | 215 | 191 | 452 (1 late) | 42 |
| 6 `ff3ec29`, `6420df7` | Grains used in place in the writer's ring; strips dropped sooner | 148 | 80 | 138 | 210 | 188 | 446 (1 late) | 48 |
| 7 `756ae77` | Overlay not redrawn while its tiles are the same; overlay blend in SIMD | 73 | 46 | 79 | 115 | 101 | 274 | 15 |
| 8–9 `41858e2`, `3748209` | Freeze hash group sums in SIMD; hidden inputs kept in place | **72** | **43** | **73** | **113** | **98** | **272** | **15** |

Notes:

- Steps 3 to 6 changed little on this host. The freeze-hash divisions are cheap on Genoa (removing them doubled the scan speed on the development machine, a QEMU vCPU without AVX2). Skipping or dropping the copy saved almost nothing: the black-alarm sum reads every 32nd pixel, so the scan touches nearly every cache line of the grain anyway, and a copy adds only a write stream.
- Step 7 halved the readers too (16 inputs: 120 % to 58 % of a core, reproduced in the interleaved run), although it does not touch them. Its own share, the overlay thread, went from about 27 % per grid head to under 1 %. The likely cause: until then the overlay thread cleared, drew, compared and copied 8 MB per head 25 times a second, which evicted the input grains from the shared L3 before the readers scanned them. This is an inference from the measurements, not shown with cache counters.
- Strips: a head draws on one thread until 3 frames in a row take more than 70 % of the interval; it drops a strip after 100 frames that would fit on one fewer within 60 %. On this shared host, scheduling noise switches 4x4 heads to two strips now and then (`compose_strips{head}`). That costs about 20 % more CPU than one thread, but no frame was late.

### Before and after, per case

Final build (step 8, `41858e2`; step 9 only changes hidden inputs and measured the same in the interleaved run). Compose is `compose_seconds` mean of the slowest head. Late and missed are summed over the heads, about 1000 frames per head expected.

| Heads | Layout | Raster | Inputs | Preview | CPU, % of a core | Compose, ms | Late / missed | After, per thread group (% of a core) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 1 | 1080p | 4 | jpeg | 120 → **31** | 15.3 → 3.0 | 43 / 0 → 0 / 0 | head 14, readers 15 |
| 1 | 1 | 1080p | 9 | jpeg | 154 → **46** | 14.9 → 2.8 | 18 / 0 → 0 / 0 | head 13, readers 31 |
| 1 | 1 | 1080p | 16 | jpeg | 209 → **70** | 15.7 → 3.0 | 47 / 1 → 0 / 0 | head 14, readers 55 |
| 1 | 2x2 | 1080p | 4 | jpeg | 148 → **44** | 11.3 → 5.7 | 0 / 0 → 0 / 0 | head 27, readers 15 |
| 1 | 2x2 | 1080p | 9 | jpeg | 187 → **59** | 12.2 → 5.5 | 0 / 0 → 0 / 0 | head 26, readers 31 |
| 1 | 2x2 | 1080p | 16 | jpeg | 242 → **83** | 12.9 → 6.0 | 0 / 0 → 0 / 0 | head 26, readers 55 |
| 1 | 3x3 | 1080p | 4 | jpeg | 139 → **43** | 10.8 → 5.5 | 0 / 0 → 0 / 0 | head 26, readers 15 |
| 1 | 3x3 | 1080p | 9 | jpeg | 221 → **77** | 12.9 → 9.0 | 0 / 0 → 0 / 0 | head 43, readers 33 |
| 1 | 3x3 | 1080p | 16 | jpeg | 277 → **100** | 13.9 → 9.1 | 2 / 0 → 0 / 0 | head 43, readers 56 |
| 1 | 4x4 | 1080p | 4 | jpeg | 127 → **41** | 10.2 → 5.2 | 0 / 0 → 0 / 0 | head 24, readers 15 |
| 1 | 4x4 | 1080p | 9 | jpeg | 196 → **73** | 11.8 → 8.1 | 0 / 0 → 0 / 0 | head 38, readers 33 |
| 1 | 4x4 | 1080p | 16 | jpeg | 289 → **113** | 14.1 → 7.8 | 6 / 1 → 0 / 0 | head 22, strips 34, readers 54 |
| 1 | 4x4 | 1080p | 16 | off | 297 → **111** | 14.6 → 7.8 | 10 / 0 → 0 / 0 | head 20, strips 35, readers 54 |
| 1 | 2+8 | 1080p | 4 | jpeg | 146 → **43** | 12.2 → 5.5 | 0 / 0 → 0 / 0 | head 26, readers 15 |
| 1 | 2+8 | 1080p | 9 | jpeg | 210 → **69** | 12.9 → 7.6 | 1 / 0 → 0 / 0 | head 37, readers 30 |
| 1 | 2+8 | 1080p | 16 | jpeg | 270 → **97** | 14.0 → 8.7 | 2 / 0 → 0 / 0 | head 41, readers 54 |
| 1 | 1 | 1080p | 16 | off | 205 → **67** | 15.5 → 2.8 | 45 / 0 → 0 / 0 | head 11, readers 54 |
| 1 | 1 | 1080p | 1 | jpeg | 96 → **20** | 15.1 → 2.9 | 17 / 0 → 0 / 0 | head 14, readers 4 |
| 4 | 2x2, 1, 2x2, 1 | 1080p | 4 | jpeg | 424 → **91** | 16.4 → 5.6 | 294 / 16 → 0 / 0 | heads 74, readers 15 |
| 4 | 2x2, 1, 2x2, 1 | 1080p | 4 | off | 424 → **83** | 17.0 → 5.7 | 419 / 29 → 0 / 0 | heads 67, readers 14 |
| 4 | 4x4 each | 1080p | 16 | jpeg | 691 → **272** | 20.2 → 9.1 | 2575 / 544 → 0 / 0 | heads 86, strips 129, readers 54 |
| 4 | 4x4 each | 1080p | 16 | off | 703 → **259** | 19.2 → 8.9 | 1831 / 207 → 0 / 0 | heads 74, strips 129, readers 53 |
| 4 | 2+8 each | 1080p | 16 | jpeg | 646 → **209** | 17.0 → 8.9 | 896 / 128 → 0 / 0 | heads 152, readers 54 |
| 4 | 1 each | 1080p | 16 | jpeg | 452 → **106** | 16.7 → 3.1 | 636 / 47 → 0 / 0 | heads 50, readers 54 |
| 1 | 1 | 540p | 16 | jpeg | 156 → **66** | 6.8 → 1.8 | 0 / 0 → 0 / 0 | head 8, readers 56 |
| 1 | 2x2 | 540p | 16 | jpeg | 160 → **74** | 5.8 → 3.7 | 0 / 0 → 0 / 0 | head 17, readers 55 |
| 1 | 4x4 | 540p | 16 | jpeg | 186 → **83** | 6.8 → 5.9 | 0 / 0 → 0 / 0 | head 26, readers 55 |

Preview: the JPEG step (`preview_seconds`) takes 4–5 ms per picture on the head thread, 5 pictures a second: 2–2.5 % of a core per head. Turning it off saves about that (4x4, 16 inputs: 113 % against 111 %; four heads: 272 % against 259 %).

### Idle heads and hidden inputs (placement)

| Case | 1.4.6 | After |
| --- | --- | --- |
| 1 head 1080p, `1`, nothing routed | 50 % | **10.5 %** |
| 1 head 1080p, 4x4, nothing routed | 72 % | **15 %** |
| 4 heads 1080p, 4x4, nothing routed | 260 % | **53 %** |
| 4 heads 1080p, `1`, nothing routed | 207 % | **34 %** |
| 1 head 960×540, `1`, nothing routed | 17 % | **6.5 %** |
| 1080p `1` + 960×540 `1`, nothing routed | 67 % | **15 %** |

- An idle head now costs about 8–13 % of a core at 1080p50 (four idle heads less one, divided by 3: 8 % with `1`, 13 % with 4x4, whose labels cover more of the frame) and about 4 % at 960×540 (1080p plus 540p, less 1080p alone). Without a preview, 2–2.5 % less. A head's compose step is 1.8–2.6 ms live for an idle 1080p frame, against 0.5 ms on its own (see below). The rest is per-frame work outside the compositor (grain open and commit, the 5.5 MB written into the output ring, the audio slot, metrics), which was not looked into.
- A routed input that no head shows is read and its alarms are scanned on every grain, as before: 3.4 % of a core per 1080p50 input after (7.5 % in 1.4.6). It is not unpacked or composed (`1` layout: 1 input 20 %, 16 inputs 70 %). The alarms need the scan: black and freeze rise on hidden inputs too, and the API and the TSL tally report them. An input that is not routed reads nothing.

### One thread, per frame (`mxl-mv-compose-bench`)

The compositor alone on one thread of the test VM, 200 frames per scene, ms best / mean. The 1.4.6 column is the same algorithm (`composeReference`) on one thread; live 1.4.6 spread it over 8 tile workers per head. Every row's output equals the 1.4.6 column byte for byte (the tool checks).

| Scene | 1.4.6 | After, AVX2 | After, SSE4 | After, scalar |
| --- | --- | --- | --- | --- |
| `1`, 1080p, 1 input | 22.1 / 22.9 | 1.06 / 1.25 | 1.10 / 1.26 | 1.18 / 1.40 |
| 2x2, 1080p, 4 inputs | 16.6 / 17.2 | 2.95 / 3.80 | 3.79 / 4.60 | 8.22 / 8.74 |
| 3x3, 1080p, 9 inputs | 20.8 / 21.9 | 5.64 / 6.39 | 5.71 / 6.42 | 10.8 / 11.5 |
| 4x4, 1080p, 16 inputs | 23.6 / 25.4 | 8.06 / 9.14 | 8.31 / 9.34 | 16.0 / 16.6 |
| 2+8, 1080p, 10 inputs | 20.5 / 22.3 | 5.77 / 6.81 | 6.41 / 7.95 | 12.0 / 13.3 |
| 4x4, 1080p, no input | 1.77 / 2.21 | 0.47 / 0.54 | 0.76 / 0.84 | 1.29 / 1.38 |
| `1`, 540p, 1 input | 3.72 / 4.12 | 0.32 / 0.34 | 0.61 / 0.64 | 1.76 / 1.90 |
| 4x4, 540p, 16 inputs | 7.95 / 8.34 | 2.19 / 2.74 | 2.77 / 3.37 | 5.74 / 6.37 |
| Reader: alarm scan of one grain (in place) | 0.95 (copy + scan 0.91) | 0.33 | | |
| NV12 preview tile 960×540 from a 1080p head | 9.2 (planar canvas) | 7.6 (packed output) | | |
| JPEG preview 480 wide | 3.8 (planar canvas) | 4.5 (packed output) | | |

### How the CPU path works now

- **Plan per frame** (`src/media/compose.cpp`): the background, letterboxes, tiles and keyed layers become layers in z order. For each band of rows where the same layers are present, every layer gets its visible spans: opaque layers above hide what is below, so hidden pixels are never computed. Tap tables (bilinear, the same float expressions and 1/1024 weights as `scaleV210Into`) are cached per placement.
- **Draw per row**, straight into the MXL output grain: Y/Cb/Cr rows of the canvas width that stay in L1, filled span by span, then the overlay's spans, then packed (SSSE3/AVX2). No planar canvas, no tile images, no blit.
- **Scaling, exact**: horizontal first on each source line, then vertical, which is the order of 1.4.6's `mix()`. AVX2 fetches both neighbours of 8 outputs with one 32-bit gather and weights them with `pmaddwd`. A row tap of weight 0 (odd whole-number ratios) needs one line. A row tap of 512 (every even ratio: 2x2, 4x4, the 2+8 tiles) adds the two lines field by field on the packed words (11-bit sums) and filters once: `(h(r0 + r1) + 1024) >> 11 = (h(r0)·512 + h(r1)·512 + 2¹⁹) >> 20`. Taps 2 apart (2:1) need no gather.
- **1:1 tiles** whose words line up (the `1` layout) are copied as packed words, with the 2 unused bits cleared as `packV210` does, except in the groups the overlay touches.
- **Overlay**: the overlay thread skips the redraw when its tiles are equal (`renderOverlay` is a function of them) and the conversion when the drawing is equal. The compose thread blends spans 16 at a time: `pmaddwd` of (overlay, canvas) by (a, 255 − a), and `x / 255` as `(x·257 + 257 + (x >> 8)) >> 16`, exact over the whole range.
- **Readers**: a grain is used in the writer's ring (the reader and instance handles are shared, so the ring stays mapped while a head draws from it) when the ring holds at least `MV_INPUT_OFFSET_GRAINS + 8` grains and the writer is not ahead of the clock. A head takes it only while it is younger than the ring less 4 grains, and a stalled writer's last grain is copied once so it holds for `MV_HOLD_MS`. Otherwise the reader copies as before, interlaced and keyed inputs included. `MV_IN_PLACE=0` always copies. The black/freeze scan is one pass with SIMD group sums.
- **Threads**: one thread per head while a frame takes under 70 % of the interval; strips on the head's workers only to keep up.
- **SIMD**: SSSE3/SSE4.1 and AVX2 kernels (`src/media/v210kernels.cpp`) with scalar twins, picked at run time; `MV_SIMD=scalar|sse4|avx2` caps them. AVX-512 was not tried.
- **Previews**: JPEG and the NV12 mosaic tile read the packed output (the same samples as the planar canvas).

### Accuracy

- Bit-exact. `tests/unit/test_compose.cpp` draws 240 random frames at each SIMD level: grids and free rectangles, fit and fill, letterboxes, tiles without a picture, 1:1 tiles with words lined up or not, bob, keyed layers, a background picture, overlays with spans and partial alpha, raster widths that are not a multiple of 6, two strips. It compares every byte with `composeReference` (the 1.4.6 path, kept as the fallback for geometry the row path does not plan, odd x or widths, which the layout code never produces). Every kernel is compared with its scalar twin on random input. The freeze hash is pinned to the 1.4.6 formula, and the NV12 preview from packed v210 to the planar one.
- Live, on the test VM: 1.4.6 and the branch ran side by side on the same 16 player outputs. The same output grain index, grabbed from both (5 grains per case), was byte-identical in 4x4 with 16 inputs, 2+8 with 16, 3x3 with 9, `1` with 4 and 2x2 with 4 at 1080p50, and 4x4 and 2x2 with 16 at 960×540: 0 differing bytes in 35 grains.

### What still limits the CPU backend

- **Reading input grains.** With 16 inputs the readers are half of what is left: 3.4 % of a core per 1080p50 input, shown or not, almost all of it the black/freeze scan, which with its every-32nd-pixel black sum touches almost the whole grain. Cheaper alarms need a semantic change: sample the black sum on the rows the freeze hash reads, or scan hidden inputs at a lower rate. Not done, because it changes alarm numbers.
- **Memory bandwidth in compose.** A 1080p 4x4 head with 16 different sources reads two of every four lines of each source, about 44 MB per frame (2.2 GB/s per head). Four such heads read 8.8 GB/s for compose and 4.4 GB/s for the readers; `unpackSum` (memory-bound) is the largest compose symbol. Decimation (lm-mxl-mixer reads every n-th line from 7.5:1) does not apply exactly: the bilinear scaler already reads only 2 lines per output line.
- **Keyed (`v210a`) and unpacked inputs** still take the 1.4.6 float scaler (`scaleInto`) into a layer, as in SPECIFICATION §5.5. They are drawn exactly but not fast.
- **Per-frame overhead outside compose**: 1.8–2.6 ms per frame for an idle 1080p head (see above).
- 2160p heads and 25p/59.94 rates were not measured.

### Is a CPU multiview viable on a GPU-less host?

Yes, on this host. One instance with four 1080p50 heads (4x4 each) and 16 inputs held 1000 of 1000 frames per head with 0 late and 0 missed, in 2.7 cores of the 16-vCPU EPYC Genoa, next to the full single-host stack. 1.4.6 needed 6.9 cores for the same case and still lost a quarter of the frames. As a rough budget for placement on this host (1080p50, JPEG preview on):

- per routed 1080p50 input: about 3.5 % of a core (readers), shown or not;
- per 1080p head: about 10–13 % idle, 14 % for `1`, 26 % for 2x2, 40–43 % for 3x3 and 2+8, about 55 % for 4x4 with 16 different sources (including strips);
- per 960×540 head: about 4 % idle, 8–26 % for `1` to 4x4.

By that budget, a 16-vCPU host of this kind could run several such instances: three instances of four 4x4 heads each come to about 8 cores. Memory bandwidth (about 13 GB/s per four-head instance here) is the likely next limit. More than one instance at a time was not measured. Leave headroom: these numbers are from a shared VM whose other load was not controlled.
