# Changelog

## 1.5.1-lm.6 (Livemotion branch `no-tsl`)

The multiviewer's own TSL receiver is gone. Tally and labels come from lm-mxl-stack only: tally over IS-07 per input (or `PUT /api/v1/tally`), labels in the layout; the stack imports TSL from other equipment itself (lm-mxl-stack `docs/tally-is07.md`, `docs/multiview.md`).

- Removed: the TSL UMD 5.0 and 3.1 listeners on `TSL_UDP_PORT`/`TSL_TCP_PORT` (no TSL port is bound any more) and their thread, `src/control/tsl.*`, the settings `TSL_ENABLE`, `TSL_UDP_PORT`, `TSL_TCP_PORT`, `TSL_V31`, `TSL_SCREEN` and `TSL_MAP`, the label text per input and `umd_source: tsl` (the caption from TSL), the TSL part of the handover snapshot, the metric `tsl_messages_total`, and TSL in the web UI (caption source, Settings group, Inputs tab path) and the docs.
- `GET /api/v1/inputs`, `/statusz` and the events WebSocket: per input `tally_colours` `{"lh", "rh", "text"}` instead of `tsl_lh`, `tsl_rh`, `tsl_text_tally` and `tsl_text`. `tally_state.path` is `is07`, `api` or `none`. Lamps, border, text tally and `TALLY LOST` are drawn as before.
- Compatibility with 1.5.1-lm.5 and older: `TSL_*` settings are ignored whatever their value, in the environment (as the stack still sets the ports on instances it created for older images), a config file (dropped from it at its next write) and `PUT /api/v1/config` / `POST /api/v1/config/import`. A layout tile with `umd_source: tsl` (API, `layouts.json`, import, handover) loads as `manual` with its `umd_text`, else `MV In <n>`, the caption it showed without a TSL label. A handover snapshot of 1.5.1-lm.5 loads without a warning; its TSL label texts and TSL tally colours are ignored (that input starts off), its `PUT` and IS-07 tally carry over. The snapshot this version writes has no TSL label, so a handover back to 1.5.1-lm.5 works too.
- Tests: `test_config.cpp` (`TSL_*` ignored in the environment, a config file and `PUT /api/v1/config`; `tally_colours`), `test_layout.cpp` (`umd_source: tsl` loads as fixed text, also in a book file), `test_handover.cpp` (a 1.5.1-lm.5 snapshot with TSL tally and a TSL caption), `test_tally.cpp`/`test_feed.cpp` on `PUT` instead of TSL; `test_control.cpp` (the TSL parser) is gone. `mosaic.sh` checks the lamps and text tally from `PUT /api/v1/tally` with invalid `TSL_*` settings (one on the web port) in the environment; `tally_is07.sh` uses `PUT` where it used TSL; `handover.py` sends TSL tally to an older A and checks that B ignores it, and that a `tsl` caption tile draws the same on both sides (`E2E_OLD_BIN` with 1.5.1-lm.5).

## 1.5.1-lm.5 (Livemotion branch `handover-0.3`)

The standby check no longer depends on one flow. On the dev VM the running multiviewer wrote its head 1 in another format than configured (a head's format changes at run time, a flow's id comes with its format), so the new version's check (`at_start` on head 1's flow for the configured format) found nobody, started active, registered the same NMOS node and, removed by the orchestrator, removed the running one's output domain (`MXL_CLEANUP_ON_EXIT`) and deregistered its node.

- `third_party/mxl_handover/mxl_handover.hpp`: [mxl-handover](https://github.com/livemotionch/mxl-handover) v0.3.0, vendored unchanged. `main` takes the process's `mxl_handover::Presence` first thing (before any flow is opened) and keeps it for the whole run: a shared lock on `.mxl-handover.lock` in `MV_STATE_DIR` (the instance's volume). `Handover::start(MV_STATE_DIR, output domain, presence)` replaces `Handover::at_start`: with `LM_HANDOVER=standby` a multiviewer is a standby while another process of the instance holds the lock, or (1.5.1-lm.4 and older, without it) writes any flow in the output domain, whatever formats its heads run at.
- Formats changed at run time: `load` sets each head's format as the old one runs it (so the standby opens the old one's flows before it is ready), logged as `handover_head_format` instead of a load warning.
- The handover's grain index counts in head 1's configured rate (the engine's start), as before, now also for `GET /api/v1/handover`'s `index` and `grain_rate` (they were head 1's composing grain and its rate now: wrong once head 1 ran at another rate). The snapshot carries it as `grain_rate` and the standby takes it; a snapshot without it (1.5.1-lm.4) leaves the standby's own (the same settings).
- Tests: `test_handover.cpp` (`grain_rate` round trip and its absence, a snapshot whose heads run other formats and another rate than configured, `Handover::start` by the presence lock and by a lockless writer of another flow); `tests/integration/handover.py` `E2E_HEAD1_FORMAT` (A's head 1 in another format when B starts) and `E2E_OLD_BIN` (A an older version).

## 1.5.1-lm.4 (Livemotion branch `handover`)

Updates without interruption (the handover, lm-mxl-stack `docs/function-handover.md`): the orchestrator moves a running multiviewer to another version without a missing grain on any head.

- `third_party/mxl_handover/mxl_handover.hpp`, vendored unchanged from [mxl-handover](https://github.com/livemotionch/mxl-handover) v0.2.0: the state machine, `/api/v1/handover` (`GET`, `freeze`, `load`, `release`, `activate`, `register`, `abort`) and the control guard. `src/app/handover.*` is the multiviewer's side.
- Started with `LM_HANDOVER=standby` next to a running multiviewer (same `NMOS_SEED`, output domain and `MV_STATE_DIR`, its own web, NMOS and TSL ports), a multiviewer is a standby: it opens the same output flows and reads its inputs but writes no grain, publishes no GPU copy and no preview, runs its NMOS APIs without registering, saves nothing (`layouts.json`, `routes.json`, `config.json`, `mediamtx.yml`) and answers 503 with `Retry-After: 1` to every request that is not a GET or the handover's (IS-05 PATCHes are refused too). Nobody writing head 1's video flow (after a reboot, or the old one gone): it starts active.
- The snapshot a frozen multiviewer hands over: the layout book, per head its layout, overlay mode (`burned`/`none`), audio follow and format, per input the tally (TSL text and colours, `PUT /api/v1/tally` colours, IS-07 values and links), the sender labels, the video and audio routes and the IS-05 connections of the IS-07 tally receivers (the standby subscribes to the same sources). `busy` is always false: nothing of a multiviewer moves like a transition.
- Once loaded, the standby draws every frame of every head into nothing (warm: the CPU compositor's strips, the overlay, the feed); it is ready when each head's flow is open and it drew 10 frames and its overlay (pictures of image tiles loaded, at most 8 s) with the state, at least 500 ms after the load. Each head writes the grains below `at` (old) or from `at` (new), in head 1's grain index (heads at another rate by their grain's time). The old one lets go of its heads' GPU copies after its last grain and stops its preview publisher and own MediaMTX; the new one takes the copies without waiting (every 100 ms for up to 5 s) and starts its preview.
- One that handed over leaves the state files and the output domain alone when it stops (`MXL_CLEANUP_ON_EXIT` too) and deregisters as usual; a standby that never registered leaves the registry alone. After `register` the new one writes its layout book and routes once.
- Clocks, timecode and animated pictures are drawn for the TAI time of the grain the overlay is for (was: the time the overlay thread ran; GIFs on the process's own steady clock), so both sides draw the same time.
- Tests: `tests/unit/test_handover.cpp` (snapshot round trip, freeze to register between two processes, a snapshot that doesn't fit, a standby's book not written, tally round trip); `tests/integration/handover.py` (two processes on real flows, two heads, IS-07, registry: no grain of either head missing or invalid around the switch, the new one's first 100 grains of each head identical to what the old one drew 50 grains before). Tools: `mxl-mv-sums` (every grain of a flow hashed), `mxl-mv-writer --moving N`.

## 1.5.1-lm.3 (Livemotion branch `livemotion`)

GPU copies of flows (`MV_GPU_FLOWS`, default `auto`) with [libmxl-gpu](https://github.com/livemotionch/mxl-gpu) v0.1.0, on the CUDA backend. Frames cross PCIe once per GPU instead of once per function, and a GPU function after the multiviewer reads the heads without a round trip through RAM.

- Inputs: a progressive input (v210, v210a) that a head shows asks for its flow's GPU copy (`mxl-gpu-agent` fills it). A grain the copy holds is copied on the device into the input's frame and checked after the copy completed, instead of being uploaded from the host grain; anything else (no agent, a new filler, a lapped slot, not there within half a grain, 4–10 ms; no wait at all while the copy does not hold the grain before, so a dead or frozen agent costs one wait) uploads the host grain exactly as before. Interlaced inputs and inputs no head shows stay on the host path; the demand is dropped while no head shows an input. A new filler (agent restart, flow re-created) is imported again.
- Heads: each head publishes its video as a native GPU copy (8 slots): the packed frame is copied into the slot on the device next to the download into the MXL grain and committed after the GPU finished, next to the MXL commit. The host grain is always written. A failed open is logged (`gpu_copy_open_failed`) and tried again every 30 s.
- Status: `gpu_flows`/`gpu_flows_active` in `GET /api/v1/info`; `gpu_copy`, `gpu_copy_frames`, `host_frames` per input leg; `gpu_copy`, `gpu_copy_grains` per head. Metrics `input_frames_total{input,source}`, `gpu_copy_fallbacks_total{input,reason}`, `gpu_copy_imports_total{input}`, `gpu_copy_wait_seconds{input}`, `output_gpu_copy_grains_total{head}`, `compose_gpu_seconds{stage="publish"}`.
- `MV_GPU_FLOWS=off`, the CPU backend, or a build without libmxl-gpu behave exactly as 1.5.1-lm.2. The image builds libmxl-gpu (`MXL_GPU_REF=v0.1.0`) and carries `libmxl-gpu.so.0` (it loads libmxl and libcuda at run time).
- Tests: `test_config.cpp` (the setting); `tests/integration/gpu_flows.sh` on a GPU host (inputs from GPU copies, heads byte for byte equal to `off`, the head copy equal to its host grains, the agent killed and back); `mxl-mv-compare` (two flows grain by grain) in the image.

## 1.5.1-lm.2 (Livemotion branch `livemotion`)

Tally over IS-07 (lm-mxl-stack `docs/tally-is07.md`, phase 3): the stack's tally reaches the multiviewer as NMOS IS-07 events, one path for every function, instead of `PUT /api/v1/tally`.

- Per input two IS-07 receivers, `MV In <n> Tally Program` and `MV In <n> Tally Preview` (boolean, WebSocket transport, the contract's IS-04 and IS-05 resources), on nmos-cpp's IS-07 support. An IS-05 activation subscribes to the source; Program lights the right lamp red, Preview the left lamp green, as the stack's `PUT /api/v1/tally` did. While an input's receivers are activated, TSL colours and `PUT /api/v1/tally` for it are ignored (`PUT` lists it in `ignored`).
- Lost link (no message for 12 s, a failed or closed connection): lamps off and an amber `TALLY LOST` caption on the input's tiles; reconnects by itself (1 s doubling to 10 s) and shows the state again.
- `tally_state` `{program, preview, link, path}` per input in `GET /api/v1/inputs`, `/statusz` and the events WebSocket; `tl` (the link) per input in the head feed's `state`; `tally_program`/`tally_preview` receiver ids in `GET /api/v1/info`. Metric `mxl_multiviewer_tally_latency_seconds{input}` (receipt − `creation_timestamp`).
- TSL and `PUT /api/v1/tally` stay (`PUT` goes in the stack plan's phase 6).
- Tests: `tests/unit/test_tally.cpp` (messages, link table, mapping, precedence), overlay caption and API in `test_media.cpp`/`test_feed.cpp`; `tests/integration/tally_is07.sh` with a fake IS-07 source.

## 1.5.1-lm (Livemotion branch `livemotion`)

A `video/v210a` input (a browser graphic with its key) costs no more than a v210 input unless a tile asks for its key.

- Tile `key` (default false): only a tile with it lays a v210a input over what is below by its key plane. Without it the tile shows the fill alone, as on an SDI fill monitor, and the input is read like v210 (in place on the CPU backend: no unpack, no generic scaler, no blend). An input is read with its key while any head's tile of it keys. Before, every v210a tile was keyed, which the CPU backend can't do at 50p.
- Web UI: "Key over what is below (v210a inputs)" in the tile inspector.
- Tests: `test_layout.cpp` (the field, a layout without it), `tests/integration/keyed.sh` (the same tiles without `key` show the fill alone).

## 1.5.0-lm (Livemotion branch `livemotion`)

Browser-drawn overlays (docs/browser-overlays.md §7, SPECIFICATION §6.5), on top of the CPU-backend work below. A multiview watched only in browsers no longer needs its overlay burned in: per 1080p head with 16 tiles × 8 meters that saves 0.4–0.7 of a core on the CPU backend and about 1.2 Mbit/s at equal quality, and text stays sharp at any window size.

- Overlay mode per head, `burned` (default) or `none` (mosaic-only: the tiles only, no overlay drawn or blended): `MV_OVERLAY`, `MV_OUT<h>_OVERLAY`, and at runtime `PUT /api/v1/outputs/{h}` `{"overlay": …}`. The overlay thread idles while its head is `none`. `GET /api/v1/outputs` shows `overlay` and `feed_clients`.
- Head feed `GET /api/v1/outputs/{h}/feed` (WebSocket): the layout (versioned, with its first grain and the tiles in head pixels), labels, tally, slates, alarms, format captions and clock settings, and the meters (binary, `MV_FEED_METER_HZ`, default 50), each stamped with the output grain index, so a browser draws exactly what the head would have burned in, on the right picture. It replaces the experiment's `/api/v1/feed` (all heads) and `MV_MOSAIC_ONLY`. Unwatched heads cost nothing but a once-a-second state refresh. A client that stops reading for 500 ms is cut off instead of stalling the feed.
- `PUT /api/v1/outputs/{h}` takes `layout_doc`: a whole layout stored and shown in one call (the function audit's "layout in one call").
- `PUT /api/v1/tally`: tally colours by input, for controllers without TSL (the stack's tally).
- Metrics `feed_clients{head}`, `feed_messages_total{head,kind}`, `feed_bytes_total{head,kind}`.
- Tests: `tests/unit/test_feed.cpp` (meters round trip, layout and state messages, feed paths, the mode from the environment and the API, `layout_doc`, tally).
- Image: `registry.apps2.livemotion.ch/livemotion/mxl-multiviewer:1.5.0-lm`, built from this branch with `docker/Dockerfile`.

## Unreleased (Livemotion branch `cpu-compose-perf`)

The CPU backend without a GPU, measured and made faster (docs/performance.md, lab run 2026-11-29: a 16-vCPU EPYC Genoa next to mxl-stack's single-host example). Four 1080p50 4x4 heads with 16 inputs: 691 % of a core with 2575 late frames in 20 s on 1.4.6, now 272 % with none. Output byte-identical to 1.4.6.

- The CPU compositor draws the frame row by row straight into the output grain (`src/media/compose.cpp`). Per frame it plans layers in z order with their visible spans (nothing hidden is drawn). Per row it unpacks the source lines it needs (an even ratio adds its two lines on the packed words first), scales horizontally in L1-sized rows, blends the overlay spans and packs. SSSE3/SSE4.1 and AVX2 kernels with scalar twins are picked at run time (`MV_SIMD` caps them). 1:1 tiles are copied as words. One thread per head, row strips only to keep up (`compose_strips{head}`). The 1.4.6 path is kept as `composeReference`, the fallback for geometry the row path does not plan and the reference of the tests.
- CPU readers use the grain in the writer's ring without a copy when the ring is long enough; a stalled writer's last grain is copied so it holds (`MV_IN_PLACE=0` always copies, `grains_copied_total{input}`). The black/freeze scan is one pass with SIMD group sums (the same numbers).
- Overlay thread: no redraw while its tiles are the same, no conversion while its drawing is the same. The blend is SIMD and exact.
- Previews (JPEG, NV12 mosaic tile) read the packed output (the same samples).
- `MV_PREVIEW_FPS=0` turns the preview off. Threads are named (`mv-in<n>`, `mv-head<n>`, `mv-tile<n>`, `mv-ovl<n>`, `mv-aud<n>`).
- Tests: `tests/unit/test_compose.cpp` (row compositor against the 1.4.6 path on random frames at every SIMD level, every kernel against its scalar twin, the freeze hash pinned to the 1.4.6 formula, the NV12 preview). Tools: `mxl-mv-compose-bench` (one thread, per scene), `mxl-mv-grab`, `tests/perf/` (the lab bench).
- Unchanged: keyed (`v210a`) and unpacked inputs still use the float scaler into a layer; CUDA backend unchanged.

## 1.4.6

Output counters on `/metrics` from the start (platform: dashboards showed "no data" for late and missed frames on 1.4.5).

- `mxl_multiviewer_output_frames_late_total{head}` and `mxl_multiviewer_output_frames_missed_total{head}` were created on their first increment, so a head that had not yet been late or missed a frame had no series. This was not new in 1.4.5: the code and the output are the same in 1.4.4 (lab: both images, CPU, no inputs, 20 s: only `output_frames_total` on `/metrics`). Earlier runs only showed the series because a frame had already been late or missed.
- Each head now exports `output_frames_total`, `output_frames_late_total` and `output_frames_missed_total` at 0 when it starts. Names, labels and meaning are unchanged.
- Unit test: the three counters at 0 for each head right after start; `tests/integration/mosaic.sh` checks that late and missed are on `/metrics` right after start.

## 1.4.5

Keyed inputs over the picture below (finding from the mxl-scopes M2 lab: the scope's key output over a picture hid the picture).

- Cause: the CPU backend scales each tile into its own image and then copies those images onto the canvas in z order. A `video/v210a` tile's key was blended into the tile's own image (luma against what that image held from the last frame, chroma not at all) and the image was then copied opaque, so the canvas under the tile (a lower tile, the background colour or `MV_BACKGROUND_FILE`) was never seen. Key 0 showed luma 0, a part key showed the fill.
- A keyed tile is now scaled into a layer that keeps the straight fill and the key, and the copy onto the canvas lays it over what is already there: key 0 keeps the canvas, 1023 takes the fill, values between mix them as `(fill × key + under × (1023 − key) + 511) / 1023`, luma and chroma (chroma by the key of the pair's first pixel). A keyed tile with nothing under it is laid over the layout background. Tiles without a key are copied as before.
- The CUDA backend already blended each tile straight onto the canvas; it is unchanged. The CPU result is now the same as CUDA's (same formula and rounding).
- No metric, setting or API change.
- `mxl-mv-writer --key K` writes a `video/v210a` flow with key K on every pixel (progressive). New `tests/integration/keyed.sh` (CI): key 0, 1023 and 512 over a picture and 512 over the background; it also passes with `MV_TEST_BACKEND=cuda` (lab).
- Known limits (both unchanged by this release):
  - A keyed tile with `scale: fit` whose aspect differs from the tile's: the whole tile rectangle is first painted limited-range black for the letterbox (both backends), so key 0 shows black there, not what is below.
  - CPU backend: keyed sources always go through the generic scaler (about 45 ms for a quarter tile from 1080p, about 183 ms for a full frame), and the keyed blend adds about 6.7 ms per full 1080p tile. Keyed tiles on the CPU backend do not hold 50p; use the CUDA backend for keyed sources.

## 1.4.4

Interlaced inputs (urgent: 1080i50 is the house format). 1.4.3 crashed (SIGSEGV, exit 139) on both backends as soon as an interlaced flow was routed to an input, for example the test player's `1080i25`.

- Cause: MXL (218ddaa) stores an interlaced flow as fields. Each grain is one field of `frame_height / 2` lines, and there are twice as many grains per second as the flow definition's `grain_rate` says. The reader copied `frame_height` lines from each grain, past the end of the mapped grain: `copyV210Scan` on the CPU backend, `copyToDevice` in `cudaUploadFrame` on CUDA.
- The reader now weaves each field with the field before it into a whole frame: on the CPU in the copy it already made (`weaveV210Scan`, alarm numbers in the same pass); on CUDA as two strided DMA copies from the MXL grains into every second line of the device frame (`cudaUploadFields`). Field order follows `interlace_mode`: grain 2k is the top field for `interlaced_tff` and the bottom field for `interlaced_bff`.
- A tile shows the newest field (bob, now for either field on both scalers), so a 50p head shows all 50 fields per second at full picture height, without combing. Tile timing, `holding`, the black and freeze alarms (also the 1.4.2 GPU ones) and `grains` run at the field rate; `input_late_grains_total` is still counted per head frame. The format caption and the API keep the definition's rate (`1080i25`, `rate_num` 25). Writers must put the first field in grain 2k (top for tff, bottom for bff); MXL does not fix the phase.
- An input's snapshot keeps the grains of `MV_INPUT_OFFSET_GRAINS + 2` frames of the slowest head (4 to 16 grains; 1.4.3 kept 4). With 4 fields (80 ms) a 25p or 29.97p head found no grain old enough for its offset and showed the tile black.
- Every grain's size is checked before it is read. A grain smaller than its flow definition implies, or an interlaced flow with an odd height, makes the video leg `unsupported` (reason `grain_too_small` or `odd_interlaced_height`): slate `UNSUPPORTED`, `format_mismatch` alarm, one `input_unsupported` log line, `mxl_multiviewer_input_unsupported_total{input,reason}`. The process keeps running, and the reader reopens the flow every 200 ms, so a writer that re-creates it with a fitting definition is shown again.
- `mxl-mv-writer` writes interlaced flows (`--interlace tff|bff`, `--y2` for the lower half). New `tests/integration/interlaced.sh` (CI): tff and bff inputs at full height and at the field rate, an interlaced flow whose definition was rewritten to progressive (unsupported, no crash, then recovered when its writer re-creates the flow), a progressive input next to them, and a second head at 25p.

## 1.4.3

GPU driver calls (platform D-234: Xid 119 GSP RPC timeouts and Xid 154 on host-03's RTX A4000, R595).

- `mxl_multiviewer_gpu_memory_bytes` is sampled every 30 s by the main thread instead of once per composed frame by each head thread. Each sample is `cudaMemGetInfo`, one RM control (`NV2080_CTRL_CMD_FB_GET_INFO_V2`, 0x20801303) that takes the driver's API and GPU locks. 1.4.2 issued 50 per second per head, which made it the process's only steady RM traffic, and a head blocked behind any other client holding those locks. Name, labels and meaning of the metric are unchanged; it now lags by up to 30 s.
- Lab (A16, R595.99.02, 4 × 1080p50, one head, WebRTC preview on NVENC; an `ioctl` counter on `/dev/nvidia*`, cross-checked with strace): 1.4.2 issues 50.2 RM controls per second (50.1 `FB_GET_INFO_V2` from the head thread, 0.1 NVENC `TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO`); this build 0.14 per second. 0 late, 0 missed.
- In steady state neither version maps, unmaps or frees GPU memory. Start, stop, and an input flow being opened again (about ten grain registrations and ten unregistrations per input) do; those are the operations after which the kernel driver sends the GSP a sysmembar (`NV2080_CTRL_CMD_INTERNAL_BUS_FLUSH_WITH_SYSMEMBAR`, 0x20800a70, the control in the D-234 Xid). No user-space call sends that control directly.

## 1.4.2

CPU fix for the CUDA backend (platform bug: test-all's multiviewer, 8 × 1080p50 on an RTX A4000, sat at its 4-core limit, 48.5 fps and 14 % late frames; each input's reader thread used 36–42 % of a core).

- The black and freeze alarms read every grain on the GPU. After the upload the reader made two CPU passes over each grain: `v210LumaSum` (black, every 32nd luma sample) and `lumaHash` (freeze, every second line in full). Two small kernels on the reader's own upload stream now compute the same numbers; they are unsigned integer sums, so they equal the CPU's bit for bit. The reader takes the result back one grain later without waiting (the alarms are 20 ms later at 50 Hz). The picture path is unchanged.
- Lab, 8 × 1080p50 on the CUDA backend (A16, Xeon Gold 6136; 4 moving and 4 flat inputs): the process went from 204 % to 83 % of a core; a reader thread from 15–20 % to 3–4 %; 0 late, 0 missed. Black and freeze fire on the same inputs as before.
- `MV_CUDA_ALARM_VERIFY=1` (lab, diagnostics): every 50th grain's device numbers are compared with the CPU's, `mxl_multiviewer_cuda_alarm_verify_total{input,result}` (lab: 408 of 408 equal). `cuda_alarm_scans_skipped_total{input}` counts grains whose scan could not be queued (two still pending).
- `mxl-mv-cuda-alarm-check` (in the image): device against CPU numbers on random, black, full-scale and odd-sized frames (720×576 to 3840×2160, 1922×1081, 6×2); exit 77 without a GPU.

## 1.4.1

Follow-up to 1.4.0.

- The WebRTC head views (Preview tab and the `head` widget) are cropped in every browser. 1.4.0 cropped them with CSS `object-view-box`, which only Chrome and Edge support, so Firefox and Safari showed the whole mosaic in every view. Each view is now a box of its region's aspect ratio with `overflow: hidden`; the page's one `MediaStream` plays in a `<video>` stretched to that box and scaled and moved with a CSS transform, so only the region shows (as mxl-replay 1.4.0).
- `tests/integration/preview.sh`: in own mode the built-in MediaMTX is killed; the test expects the supervisor to start it again (`restarts` 1) and the stream to be `publishing` again, as shared mode already did with its separate MediaMTX. A comment on `statusz` says why `"a, b"` compares against a tuple: the expression is printed in parentheses, so it prints `(a, b)`.

## 1.4.0

WebRTC previews of the heads as one stream, the platform's preview contract (platform spec §11.5, D-185; as mxl-webrtc-monitor 1.3.0), and operator-screen widgets. Without new settings the multiviewer behaves as 1.3.0 (JPEG previews).

### Preview

- `MV_PREVIEW_MODE` (new, `jpeg` or `webrtc`, default `jpeg`). Never both: `jpeg` is the 1.3.0 JPEG per head and publishes nothing; `webrtc` encodes no JPEG (`/preview.jpg` answers 404) and puts every head into one 1920×1080 mosaic: one head fills it, two to four heads get a 960×540 quarter each (2×2, reading order; other aspect ratios keep theirs, centred). Each head is scaled into its place at `MV_PREVIEW_FPS` on the GPU in the compose path (CPU backend: on the CPU), and one thread encodes the mosaic once: H.264 with NVENC, or x264 when NVENC cannot be opened (logged as `preview_nvenc_unavailable`), 4 Mbit/s CBR, one-second GOP.
- `GET /api/v1/preview/map`: each head's `x`, `y`, `w`, `h` in the mosaic. The Preview tab plays the one WebRTC stream and shows the selected head's region (CSS `object-view-box`, Chromium-based browsers); in `jpeg` mode it shows the JPEG as before.
- Preview contract: `PREVIEW_PUBLISH_URL` (RTSP base of a shared MediaMTX; set, the stream goes there and no MediaMTX is started), `PREVIEW_PATH_PREFIX` (default `mxl-multiviewer`; the stream is `<prefix>/heads`), `PREVIEW_WHEP_URL` and `PREVIEW_HLS_URL` (public bases; empty is the own MediaMTX). Without `PREVIEW_PUBLISH_URL` the image's MediaMTX 1.20.1 (`/usr/local/bin/mediamtx`, MIT licence in `/usr/share/doc/mediamtx/`) runs as a supervised child process (restart with backoff, SIGTERM and SIGKILL on shutdown) on its own ports: `MEDIAMTX_RTSP_PORT` 8754 (127.0.0.1), `MEDIAMTX_WHEP_PORT` 8789, `MEDIAMTX_HLS_PORT` 8788, `MEDIAMTX_ICE_UDP_PORT` 8389 (UDP and TCP). They miss mxl-webrtc-monitor's and the FlowXer engine's.
- The publish state (`connecting`, `publishing`, `error` with the error), the encoder, the mode and the built-in MediaMTX are in `/statusz` (`preview`) and the metrics `mxl_multiviewer_preview_mode{mode}`, `preview_publish_mode{mode}`, `preview_publish_state{state}`, `preview_encoder{encoder}`, `preview_frames_total`, `preview_encode_seconds`, `preview_seconds{head}` and `compose_gpu_seconds{stage="preview"}`. `GET /api/v1/info` has `preview_mode` and the playback URLs (`preview`). Readiness does not depend on the preview.
- `MV_OUTPUTS` goes up to 4 (`MV_OUT4_*`), so four heads fill the 2×2 mosaic.

### Tile rectangle (correction of the layout options)

- A tile's rectangle is its hard boundary: nothing of the tile is drawn outside it (picture, caption bar, audio bars, lamps, borders, alarm labels). The overlay clips every tile to its rectangle.
- Caption (UMD): `umd_position` is `top` or `bottom` (default `bottom`), and the new `umd_overlay` (default true) says whether the bar lies over the picture or has its own strip of the tile, the picture scaled into the rest. The 1.3.0 values are accepted and migrated: `top-inside`/`bottom-inside` are that edge over the picture; `top-outside`/`bottom-outside`, which drew the bar outside the tile, are now that edge in a strip inside the tile. There is no position outside the tile any more.
- Audio bars: `audio_bar_position` is `left`, `right` (default) or `centre`, and the new `audio_bar_overlay` (default true) says whether they lie over the picture or have their own strip (left and right only; centred bars are always over the picture). The 1.3.0 values are accepted and migrated: `left-beside`/`right-beside` are that side in a strip, `overlay` is `centre`.
- With a caption strip and a bar strip the picture's area is the tile less both; fit and fill work on that area as before. CPU and CUDA place the picture the same way.
- A layout file with 1.3.0 values is read as before; each value is logged (`layout_repaired`) and the file uses the new names from the next save, which 1.3.0 cannot read.
- Layout editor: "Position" (Top, Bottom; Left, Centre, Right) and "Over the video" replace the long lists; the canvas shows a strip with a dashed edge. Imported layouts with 1.3.0 values open with the new options.

### Widgets

- `GET /widgets` lists the operator-screen widgets: `head` (`{head}`, one head's preview, WebRTC region or JPEG, at least 480×270) and `tile-editor` (`{head}`, the tiles of the layout the head shows and the layout editor's tile inspector with Save, at least 600×400). Origins listed in `WIDGET_FRAME_ANCESTORS` get `Access-Control-Allow-Origin` on it (GET).
- `GET /widget/<id>?head=<h>[&theme=dark|light|transparent]`: the widget page without app chrome, on this multiviewer's own API. The `/widget` routes send `Content-Security-Policy: frame-ancestors <WIDGET_FRAME_ANCESTORS>` (new, default `'self'`) and no `X-Frame-Options`. The page posts `widget-ready` and `widget-size` to its parent.

### Build

- The build needs `libavcodec-dev`, `libavformat-dev` and `libavutil-dev`; the image installs `libavcodec60`, `libavformat60` and `libavutil58` (Ubuntu's FFmpeg 6.1, a GPL build because of x264) and copies `/mediamtx` from `bluenviron/mediamtx:1.20.1`. It sets `NVIDIA_DRIVER_CAPABILITIES=compute,video,utility`, so the container toolkit injects the NVENC library.
- CI runs `tests/integration/preview.sh` against the MediaMTX 1.20.1 release binary.

## 1.3.0

TSL 5.0 tally per field, and display options from the platform rollout of 1.2.1.

### Overlay

- The left lamp of a caption shows the TSL LH tally and the right lamp the RH tally. Before, both lamps showed one combined colour. An off lamp is still not drawn.
- The border keeps the combined colour: text tally, else RH, else LH.
- Alarm display per tile: `alarm_border` and `alarm_labels` (both on by default) and `alarm_label_position` (`top-left`, `top`, `top-right`, `bottom-left`, `bottom`, `bottom-right`; default `top`). Every active alarm now has its own label in its own colour, stacked from that position; before, a tile showed only the most severe one. With one alarm the default looks as before.
- Image tiles (`content: image`): a picture from an http(s) URL (`image_url`) or one stored in the configuration volume (`image_file`), PNG, JPEG, GIF, or WebP, fit or fill. Animated GIFs play. At most 8 MiB, 4096 × 4096 pixels, 32 megapixels over all frames; type, magic bytes, and size are checked. URLs are fetched on a worker thread (3 s to connect, 10 s in all, through the environment's proxy), never on the render path; a failure shows `NO IMAGE` with the reason and is retried after 30 s. Image tiles are drawn over the video tiles.
- Audio bars beside the picture: `audio_bar_position` `left-beside` and `right-beside` give the bars a strip of the tile and scale the picture into the rest (CPU and CUDA alike). `left`, `right`, and `overlay` stay over the picture.
- New tile option `audio_bar_scale` (default on): off hides the level scale (ticks and dBFS labels) beside the audio bars.
- New tile option `umd_align`: the caption text sits left (default, as before), centre, or right. Text wider than the bar is cut and ends with `…`.
- New option `tally_text`: the text tally colours the caption background (the text turns black on it) while the text tally is not off. The layout sets the default (`tally_text`, false); a tile can set `true` or `false`, or `null` to follow the layout. A head gets it by showing a layout that has it.

### Build

- The image installs `tzdata`, `libcurl4t64`, `libwebp7`, and `libwebpdemux2`; building needs `libcurl4-openssl-dev` and `libwebp-dev`.

### Behaviour

- UTF-16 TSL labels are decoded as UTF-16; non-ASCII characters (`ü`) were broken on the wall and in the API.
- A TSL 3.1 tally sets both lamps and the text tally, so 3.1 looks as before.
- Freeze: the alarm rises when the picture has not changed for `MV_FREEZE_MS` (new setting, default 2000, at least 1000) and clears after `MV_ALARM_CLEAR_MS` of motion. Before, it compared two grains in a row: a source that repeats grains (25p in 50p, the browser source) kept the alarm up for good once a still moment had raised it. The hash now sums the luma of every second line per block of a 32×18 grid, so a clock or a ticker counts as motion; it sampled about 4096 single pixels before.

- Start layout per output: "Use as start layout" in the layout editor stores the layout an output shows after a restart (`start_layouts` in `layouts.json`). Activating another layout does not change it. At start, `MV_OUT<h>_LAYOUT` or `MV_ACTIVE_LAYOUT` set in the environment still win; after them come the start layout, then the layout shown last (as in 1.2.1).
- Clocks with local time drew UTC: the image had no time zone database. The image now has `tzdata`, so `TZ` works; the new setting `MV_TIMEZONE` (an IANA name such as `Europe/Zurich`, checked at start) overrides it.

### Web UI

- Layout editor: "Text tally as caption background" per tile (as the layout, on, off) and per layout.
- The layout editor draws local clocks in the multiviewer's time zone, not the browser's.
- Layout editor: "Use as start layout" per output, with a note when the environment sets the start layout.
- Layout editor: "+ Image" tiles with a web address or a stored picture (upload, choose, delete) and a preview on the canvas.
- Layout editor: an Alarms panel per input tile (border, labels, where the labels stack).
- Layout editor: audio bar positions grouped as over or beside the picture; the tile preview shows the strip.
- Layout editor: audio bar level scale on or off ("Apply to all input tiles" copies it too).
- Layout editor: caption text alignment. The caption positions are grouped and explained: "over the picture" (in the tile; the picture keeps its size) or outside the tile.

### API

- `GET /api/v1/inputs`, `/statusz`, and the WebSocket: `tsl_lh`, `tsl_rh`, and `tsl_text_tally` per input, next to `tally` and `tsl_text`.
- Layouts carry `tally_text` on the layout and on each tile. A value that is not `true` or `false` (or `null` on a tile) is rejected with 400.
- `GET /api/v1/info`: `timezone` (the zone of local clocks) and `utc_offset_s`.
- `GET /api/v1/images`, and `GET`, `PUT`, `DELETE /api/v1/images/{name}`: stored pictures of image tiles. Request bodies over 16 MiB are refused with 413.
- Layouts: tile options `alarm_border`, `alarm_labels`, `alarm_label_position`, `umd_align`, `audio_bar_scale`, `image_url`, `image_file`; `audio_bar_position` `left-beside` and `right-beside`; `content` `image`. Bad values are rejected with 400. Saved layouts without them load as before and look the same.
- `PUT /api/v1/outputs/{h}` takes `start_layout` (a layout name, or `null`); each output in `GET /api/v1/outputs` and the WebSocket has `start_layout` and `start_layout_env`. The layout book has `start_layouts`.

## 1.2.1

Fixes from the platform rollout of 1.2.0.

### Behaviour

- A head starts on the layout last chosen for it (Activate, or `PUT /api/v1/outputs/{h}`), else on `MV_OUT<h>_LAYOUT` when set, else on the layout book's active layout. Before, every head started on `MV_ACTIVE_LAYOUT` (default `2x2`) although `layouts.json` named another active layout, and a layout set with `PUT /api/v1/outputs/{h}` was lost at the next start. The book file keeps the choices in `heads`.
- Layouts that are unedited 1.1.x built-in presets get the 1.2 preset defaults (audio bars on) at the first start; edited layouts stay as they are. The original file is kept once as `layouts.json.bak`, `layouts_migrated` lists the layouts, and the book records `preset_revision: 2`, so later starts change nothing. An imported 1.1.x book is migrated the same way.

### Web UI

- Layout editor: "Preset defaults…" resets a built-in preset to today's definition (after a confirmation, unsaved until Save); "Apply to all input tiles" copies the audio bar settings of the selected tile to every input tile.

### API

- `GET /api/v1/presets`: today's built-in presets.
- `GET /api/v1/layouts` and the export carry `heads` and `preset_revision`.

## 1.2.0

### Web UI

- New look shared with the other LeeO86 MXL UIs (mxl-st2110-gateway, mxl-browser-source): header with node label, status pills and version, banners for errors and lost connections, tabs that keep their place in the address (`#layout`), panels, pills, light and dark theme.
- **Layout editor**: add input, clock, label, and empty tiles; duplicate, delete, forward/backward; drag, resize, and arrow keys snap to `MV_GRID` (from the API; it was fixed at 24); a preview of each tile with its source name, caption, live audio levels, or clock. The inspector sets the tile content (input and scale, analogue or digital clock with time zone and timecode, label text), the caption (UMD, explained on the page: NMOS sender label, fixed text, or TSL, with its text, position, size, and background), audio bars (channels, first channel, position, RMS, zones), tally, overlays, and the layout background. Save, Save as, Discard, New, Delete, Activate, Import and Export of one layout or the whole book. Unsaved changes are marked and survive tab switches; a lost WebSocket no longer reloads the layouts and wipes edits.
- **Preview**: picture at `MV_PREVIEW_FPS` (was polled once a second), head selector, layout on air with Activate, output counters.
- **Inputs**: video and audio state, source, format, live PPM bars with peak hold and clip per channel, alarms, receiver ids, how to route.
- **Alarms**: table with severity and since when; explanation of each alarm.
- **Settings**: every setting with its origin and a one-line description, editing of file values, JSON and `KEY=value` export (download, copy), import from a file or pasted text.

### Overlay

- Built-in presets show audio bars on every input tile (two channels on the right). Saved layouts keep their setting.
- Audio bars have a PPM scale (0 to −60 dBFS) with labels when there is room, zones by position on the bar, a 2 s peak-hold line, and a clip light. They are drawn on input tiles only, keep clear of the caption, and are dim and crossed out when the input has no audio routed.
- Slates: after `MV_HOLD_MS` without a frame the tile is black with `NO SIGNAL` (or `WAITING` while the flow is missing) and the input name; an input without a video route shows `NOT ROUTED`. Before, the last frame stayed forever.
- The layout `background` colour is drawn on the CPU and CUDA backends (it was always black); letterbox areas stay black.
- Alarm borders inside the tally border, red for no signal, black, freeze, and clip, amber for silence and format; amber badges for amber alarms.
- Digital clocks, timecode, labels, and slates are sized to the tile; `clock_style` accepts `analog`; unknown clock styles and zones are rejected instead of becoming digital UTC.

### Behaviour

- The `is04` caption is the routed sender's label from the registry Query API (looked up by sender id, or by flow id when the route has none), then the tile's text, then the MXL flow label, then `MV In <n>`.
- The audio leg is read on its own: from its own domain and sender, without a video route, re-opened on a re-route, metered on every sample, with the states `running`, `waiting`, and `no_signal`.
- The `no_signal` alarm rises (it never did); the video state goes `holding` and then `no_signal` when frames stop. `silence` also rises when routed audio does not arrive.
- An input recovers when its source writer restarts (the writer re-creates the flow): video and audio open the new flow without a re-route. Before, video stayed on the old flow with a frozen picture.
- Audio-follow copies only the samples of each output frame from a ring buffer.
- Activating a layout or changing `audio_follow` while a frame was being composed could be undone by that frame; on the CPU backend most activations were lost. Fixed.
- Layout names with `+`, spaces, or quotes work in the API paths (percent-decoded), and quotes and backslashes in names, captions, and labels no longer break `GET /api/v1/layouts` and `layouts.json`.
- `POST /api/v1/config/import` skips settings that come from the environment (listed in `skipped`) instead of failing.
- Every head keeps a layout that exists: an import that drops a head's layout switches that head to the book's active layout (`heads_moved`), a book without layouts is refused, a layout on a head cannot be deleted, and `PUT /api/v1/outputs/{h}` rejects an unknown layout (404) and `audio_follow` outside 0 to `MV_MAX_INPUTS` (400).
- Audio bars stay within the 16 metered channels (first channel + count ≤ 16).
- `layouts.json` from an older release with values 1.2.0 rejects (audio zones out of order, bars past channel 16, unknown clock values) is repaired at start and logged; a file that cannot be read is renamed to `layouts.json.bad` instead of being overwritten by the next save.

### API

- `GET /preview.jpg?head=<h>`: the preview of heads 2 and 3.
- `GET /api/v1/alarms`: `severity` and `since` per alarm.
- `GET /api/v1/inputs` and the WebSocket: `hold_dbfs` and `clip` per channel.
- `GET /api/v1/info`: `label`, `grid`, `preview_fps`, `hold_ms`.

## 1.1.3

- A new output `domain_def.json` carries `tags` (empty), as BCP-007-03 requires (`id`, `label`, `description`, `tags`). An existing file is still not rewritten. The integration test checks the four fields.

## 1.1.2

### Performance

- The CPU backend keeps real time. On the lab (2× Xeon Gold 6136, no GPU, 1080p50 output, 4x4 layout) 4 inputs went from 973 of 1000 frames (572 late) on 3.7 cores to every frame on 1.7 cores, and 16 inputs from 503 of 1000 frames on 11.7 cores to every frame (1 late) on 5.9 cores (`docs/performance.md`).
  - Readers keep a pooled copy of the packed grain instead of unpacking it into a new 8 MB planar frame; the scaler unpacks only the source lines a tile touches and uses integer taps computed once per placement (within 1 of the float scaler, exact on flat areas).
  - The black and freeze alarms take their samples while the grain is copied line by line; as a separate pass they read most of each frame from memory again.
  - Tiles run on a persistent worker pool into reused images instead of a new thread and image per tile per frame.
  - The overlay is converted to YCbCr once per drawing on the overlay thread; the compose thread blends only its visible spans, in integers.
- The CUDA backend uses less CPU (16 inputs: 2.9 → 1.8 cores): the alarms read the packed grain in one pass.

## 1.1.1

### Behaviour

- After a restart, a route restored from `routes.json` is also the receiver's IS-05 `active` and `staged` document (`master_enable`, `sender_id`, `mxl_domain_id`, `mxl_flow_id`) and its IS-04 subscription. The input was routed, but IS-05 said inactive, so a controller saw a disconnected receiver (platform guideline G9).

## 1.1.0

### Performance

The CUDA backend no longer moves frames through the CPU. Measured on an NVIDIA A16 (one GA107, PCIe Gen4 x4), 16×1080p50 into 1080p50 went from 581 of 1500 frames to all frames with no late frame, and 16×1080p50 into 2160p50 ran one hour without a late or missed frame (compose 8.6 ms, 3.5 cores); numbers in [docs/performance.md](docs/performance.md).

- Each input grain is uploaded once, by its input thread on its own CUDA stream, straight from the MXL grain (page-locked on first use) into a device frame. Compose reads the packed v210 in place. On the CUDA backend the CPU no longer unpacks, copies or allocates per grain; black and freeze read the same luma samples from the packed grain.
- Every head composes from the same device frames and writes the packed result by DMA into the open MXL output grain.
- The overlay is drawn on its own thread per head at `MV_OVERLAY_HZ`. Compose uploads only the areas that changed since the overlay on the device; the background is uploaded once.
- Inputs wait for their next grain instead of polling every 2 ms, and parse the flow definition once per opened flow.
- The preview reads the written grain at preview size instead of unpacking the whole output.

### Metrics

- `mxl_multiviewer_compose_gpu_seconds{head,stage}`: GPU time per compose stage (`background`, `tiles`, `overlay`, `pack`, `download`) from CUDA events.

### Behaviour

- On the CUDA backend an input whose upload fails is unpacked on the CPU as before. When compose fails for about half a second in a row, all inputs go back to the CPU (`cuda_disabled` in the log); before that, failed frames show those inputs black.

## 1.0.0

Stable settings, HTTP API, and process behaviour for the MXL platform. A later break is 2.0.0.

### Settings

New names, all optional. Existing names keep working.

| Name | Default | Notes |
| --- | --- | --- |
| `MV_STATE_DIR` | `/config` | `config.json`, `layouts.json`, and `routes.json` |
| `MXL_CLEANUP_ON_EXIT` | `false` | remove this process's output domain on shutdown |
| `NMOS_QUERY_ADDRESS` | registry address | Query API host |
| `NMOS_QUERY_PORT` | registry port + 1 | Query API port |
| `NMOS_LABEL` | empty (`HOST_ID`) | node label and device label prefix |
| `NMOS_HOST_ADDRESS` | first non-loopback IPv4 | the only announced address |
| `NMOS_TAGS` | `{}` | JSON object of string arrays on the node and device |
| `MXL_OUTPUT_DOMAIN_DIR` | | alias of `MV_OUTPUT_DOMAIN_DIR` |
| `MXL_OUTPUT_DOMAIN_ID` | | alias of `MV_OUTPUT_DOMAIN_ID` |

`HOST_ID` is still the label and the default seed. It is not the node href. `NMOS_DNS_SD=false` skips DNS-SD browse and mDNS advertisement. The image links the DNS-SD client library and does not run avahi-daemon.

Layouts used to be stored beside `MV_CONFIG_FILE` when that was set and `MV_LAYOUTS_FILE` was empty. They now default to `<MV_STATE_DIR>/layouts.json`. Set `MV_LAYOUTS_FILE` to keep the old path.

### Behaviour

- SIGTERM and SIGINT exit 143 after media is released, the NMOS node is deleted from the registry, and (when asked) the output domain directory is removed. Exit 0 remains `--help`.
- A TCP or UDP port that cannot be bound, including TSL, exits 75.
- An existing `domain_def.json` with a different id is logged and left as it is.
- `WEB_ENABLE=false` returns 404 for the UI, the preview, and mutating methods. Probes, metrics, and GET APIs stay.
- Active media routes are restored from `<MV_STATE_DIR>/routes.json`. The IS-05 active document is rebuilt inactive until the next PATCH.
- `/readyz` is 200 only while the composer is fresh and, when a registry is configured, the Query API lists the node.

### API

- `GET /api/v1/config/export` returns one JSON document: `version`, `secrets`, `settings`, `layouts`, `routes`.
- `POST /api/v1/config/import` restores that document. There are no secrets, so `secrets` is false and nothing is omitted. Routes apply on the next start.

### Image and deploy

- `ghcr.io/leeo86/mxl-multiviewer` on `vX.Y.Z` publishes `X.Y.Z`, `X.Y`, and `X`. Those tags are not moved. `main` publishes `nightly-dev` and `git-<sha>`. The `latest` tag is no longer published.
- Kubernetes examples use the pod network, `/config`, `/livez` and `/readyz`, and `ghcr.io/leeo86/mxl-multiviewer:1.0.0`.
