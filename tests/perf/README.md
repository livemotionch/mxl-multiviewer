# CPU bench (lab)

The scripts behind docs/performance.md, lab run 2026-11-29. A Linux host with Docker, and nothing
of a running stack is touched: the bench has its own MXL domain and IS-04 stand-in.

1. A private domain and inputs: `mkdir -p /dev/shm/mvbench/player`, then
   `python3 tests/integration/fake_registry.py 23210 &`, then an `mxl-test-player` container with
   `PLAYER_OUTPUTS=16`, `PLAYER_FORMAT=1080p50`, `MXL_DOMAIN_SCAN_PATH=/dev/shm/mvbench`,
   `MXL_OUTPUT_DOMAIN_DIR=/dev/shm/mvbench/player`, `NMOS_REGISTRY_PORT=23210`,
   `NMOS_QUERY_PORT=23210` (127.0.0.1) and its own `NMOS_PORT` and `WEB_PORT`, `--network host`,
   `/dev/shm/mvbench` mounted.
2. Builds under `$MVBENCH` (default `~/mvbench`), each `<build>/mxl-multiviewer`, and an image
   with their libraries as `$MVBENCH_IMAGE` (the build stage of `docker/Dockerfile` without CUDA
   will do). A stock image runs as `--build image:ghcr.io/leeo86/mxl-multiviewer:1.4.6`.
3. One case: `python3 tests/perf/bench.py --build <build> --label <label> --inputs 16 --layouts 4x4`
   (`--layouts 4x4,1` for two heads, `--formats` per head, `--preview jpeg|webrtc|off`,
   `--perf <file>` records `perf` for 8 s). All cases: `tests/perf/matrix.sh <build> <label>`.
   `tests/perf/table.py [label ...]` prints the results.
4. Output equality: `python3 tests/perf/compare.py <buildA> <buildB> <layout> <inputs> [format]`
   runs both builds on the same inputs and compares 5 output grains of the same index byte for
   byte (needs `mxl-mv-grab`, `$MVBENCH_GRAB`).

`mxl-mv-compose-bench [frames] [scene]` times the compositor on one thread without MXL.
