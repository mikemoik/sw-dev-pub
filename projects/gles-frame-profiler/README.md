# gles-frame-profiler

CPU + GPU frame profiling for GLES 3 / EGL applications on Linux. Its job is to show where frame time goes: CPU work, GPU passes, or waiting on sync. It complements the GPU vendor's profiler (e.g. PVRTune on PowerVR), which answers why a pass is slow. So far it holds two tools:
- **`gles_probe`** shows what a driver offers for in-app GPU timing and what hardware tessellation costs.
- **`terrain_bench`** compares hardware tessellation with geometry clipmaps for terrain.

The profiling library follows once the probe has run on the target.

**Owner:** swdevos · **Status:** tools tested on the host (NVIDIA, Mesa llvmpipe), not yet on a board · **Version:** 0.0.1 (C++17) · **License:** MIT (repo root)

## gles_probe

Opens an off-screen GLES 3 context. Prints the driver identity, the EGL/GL extensions and the GPU clocks from devfreq. It then times a calibrated render pass (clear + full-screen fragment loop) of n and 4n iterations with each method:

| | Method | Needs |
|---|---|---|
| A | `glFinish` around the pass, CPU clock (reference, stalls) | — |
| B | timer queries: elapsed time and GPU timestamps, plus which CPU clock they follow | `GL_EXT_disjoint_timer_query` |
| C | EGL fence after the pass, a waiter thread stamps the wake-up | `EGL_KHR_fence_sync` |
| D | native fence fd, kernel signal timestamp (`SYNC_IOC_FILE_INFO`) | `EGL_ANDROID_native_fence_sync` |

A method works if its times match A and the 4n/n ratio is near 4. C and D also time pass 4n right after pass n, as the difference of the two signal times.

**E** measures tessellation, from GLES 3.2 core or `GL_EXT/OES_tessellation_shader`. It draws 16×16 quad patches tessellated at levels 1, 2, 4, … up to 64, against an indexed grid with the same triangle count. Both read the same height texture. Each is timed at 1920×1080 and at 64×36, where nearly only the geometry work is left. `generated` is the triangle count from `GL_PRIMITIVES_GENERATED`. A tess/mesh ratio that grows with the level points to emulation or a geometry bottleneck.

```sh
gles_probe [--platform auto|surfaceless|default] [--size N] [--reps N] [--target-ms T] [--no-lists]
           [--no-tess] [--tess-max-level L]
```

Exit code 0 means the report was written; 77 means no GLES 3 context.

## terrain_bench

Renders the same procedural height field with both methods, off-screen at 1920×1080 and 64×36, with the same fragment shader. The height field is 8192² at 1 m, stored as an R16F texture with a full mip chain.

- **`tess K`:** patches of 64 m. Edge level = K × edge length / distance (1–64). Patches beyond the view distance are dropped.
- **`clip n`:** n × n cells per level, finest cell 1 m, levels doubling until they reach the view distance. Vertices blend into the coarser level towards each ring's outer edge, so there are no cracks.
- **Camera paths:** `drive` (1.5 m above the ground, 100 km/h) and `fly` (300 m, 100 m/s), both on a circle of 1.5 km radius. View distance 2 km.

Each frame is rendered on its own (`glFinish` before it). The CSV and the table give:
- triangles per frame (`GL_PRIMITIVES_GENERATED`)
- frame time (until `glFinish` returns): median, p95 and max
- CPU submit time
- GPU time from timer queries, where available

Compare the methods at equal triangle count. Equal triangles don't mean equal quality, so check the frames that `--dump-dir` writes (PPM, one per method/parameter/path). Texture streaming for terrain larger than GPU memory is not modelled: both methods read the same texture.

```sh
terrain_bench [--methods tess,clip] [--scenarios drive,fly] [--res full,tiny]
              [--tess-k 4,8,16,32,64] [--clip-n 32,64,128,256] [--dem 8192] [--view-dist 2000]
              [--speed-kmh 100] [--warmup 30] [--frames 300] [--csv FILE] [--dump-dir DIR]
              [--loop SECONDS] [--platform auto|surfaceless|default]
```

`--loop S` keeps rendering only the first method/parameter/scenario/resolution for S seconds, so a profiler can capture it. Frames carry a debug group, e.g. `tess 32 drive`.

## Host build and test

Needs CMake ≥ 3.21, a C++17 compiler, pkg-config, and EGL + GLESv2 with headers.

```sh
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
```

## On the board (from Ubuntu 24.04)

The board is reached over ssh on its Ethernet port. The binaries are cross-built with the board's Yocto SDK, e.g. TI Processor SDK Linux installed under `~/ti-processor-sdk-linux-*`.

```sh
sudo apt install cmake g++ pkg-config python3-matplotlib
tools/board_run.sh root@<board-ip>                      # SDK_DIR=<sdk> if not under ~/
python3 tools/plot_bench.py results/<date-time>/bench.csv
```

`board_run.sh`:
1. Builds both tools into `build/target/`.
2. Copies them to `/tmp/gles-frame-profiler/` on the board.
3. Runs the probe, then the full benchmark (a few minutes); extra arguments go to `terrain_bench`.
4. Fetches into `results/<date-time>/`: `board.txt`, `probe.txt`, `bench.txt`, `bench.csv` and the frame dumps (about 6 MB each).

`plot_bench.py` writes `bench.png`: frame time (and GPU time) against triangles, one panel per path and resolution.

For steady numbers, stop the compositor while measuring if the image runs one (e.g. `systemctl stop weston`).

PVRTune on PowerVR: start PVRPerfServer on the board, connect PVRTune from the PC to the board's IP, then run one combination in a loop:

```sh
ssh root@<board-ip> /tmp/gles-frame-profiler/terrain_bench --methods tess --tess-k 32 \
    --scenarios drive --res full --loop 60
```
