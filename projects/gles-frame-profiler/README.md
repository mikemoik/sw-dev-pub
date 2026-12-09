# gles-frame-profiler

CPU + GPU frame profiling for GLES 3 / EGL applications on Linux. Its job is to show where frame time goes: CPU work, GPU passes, or waiting on sync. It complements the GPU vendor's profiler (e.g. PVRTune on PowerVR), which answers why a pass is slow. So far it holds two tools:
- **`gles_probe`** shows what a driver offers for in-app GPU timing and what hardware tessellation costs.
- **`terrain_bench`** compares hardware tessellation with geometry clipmaps for terrain, and measures what streaming the clipmap levels costs.

The profiling library follows once the probe has run on the target.

**Owner:** swdevos · **Status:** tools tested on the host (NVIDIA, Mesa llvmpipe) and in the container against a stand-in board, not yet on a real board · **Version:** 0.2.0 (C++17) · **License:** MIT (repo root)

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

Renders the same procedural height field with both methods, off-screen at 640×512 (`--res full,tiny` adds 80×64, where nearly only the geometry work is left), with the same fragment shader. The height field is 8192² at 1 m, stored as an R16F texture with a full mip chain.

- **`tess K`:** patches of 64 m. Edge level = K × edge length / distance (1–64). Patches beyond the view distance are dropped.
- **`clip n`:** n × n cells per level, finest cell 1 m, levels doubling until they reach the view distance. Vertices blend into the coarser level towards each ring's outer edge, so there are no cracks.
- **`stream n`:** `clip n`, but each level reads its heights from a texture of its own, (n+4)² texels, that follows the camera (toroidal: texel x at x mod (n+4), `GL_REPEAT`). Per frame only the columns and rows that came into a level's window are uploaded, from the CPU copy of the mip chain: through a pixel unpack buffer (`--upload pbo`, a ring of 3, orphaned on map) or straight from client memory (`--upload direct`). The picture is the same as `clip`; the difference is the update cost (CPU time and kB per frame, inside frame and GPU time). Reading from disk or decompressing is not modelled.
- **Camera paths:** `drive` (1.5 m above the ground, 100 km/h) and `fly` (300 m, 100 m/s), both on a circle around the centre, 1.5 km radius or less so the view stays on the height field (996 m at the default view distance of 3 km).
- **Terrains (`--terrain`):** both LOD rules look only at the distance, so the triangle count hardly depends on the terrain. The terrain decides the error and the overdraw.
  - `hills` (default): 11 octaves of value noise, 0–400 m.
  - `flat`: 0 m. No error possible, least overdraw; the lower bound.
  - `ridges`: ridged noise with sharp crests at every scale, which coarse levels and low K flatten.
  - `terraces`: the hills in 25 m steps with cliffs a few metres wide, the detail a distance-based LOD drops first.
  - `fins`: 26 radial walls, 80 m high, across both paths. High depth complexity: `tess` draws its patches in a fixed row order (partly back to front), `clip` from fine to coarse (front to back). In `fly`, no setting keeps the far fins.

First a check per method: one `fly` frame drawn with the usual face culling, with the other side culled, and without culling, and the share of pixels showing terrain for each. If the driver flips the winding of tessellated triangles, tess switches to `glFrontFace(GL_CCW)`. No terrain at all marks that method's runs as invalid. For `stream`, on the first terrain that isn't `flat`: stream 3 s of each path in `--scenarios` frame by frame, then compare the last frame against `clip` per pixel. They match exactly on Mesa llvmpipe, and on about 99 % of the pixels on NVIDIA (filtering precision). 5 % or more of the pixels off marks the stream runs as invalid; one texel off shows on about half of them.

Each frame is rendered on its own (`glFinish` before it). The CSV and the table give:
- triangles per frame (`GL_PRIMITIVES_GENERATED`)
- frame time (until `glFinish` returns): median, p95 and max
- CPU submit time
- GPU time from timer queries, where available
- error at 640×512, from `--error-frames` frames per run (default 4, not timed): the distance to the surface per pixel against a reference of 1 m triangles from mip 0, within 95 % of the view distance. Relative error mean and p95 over pixels where both show terrain, plus `sil%`, the share of pixels where only one of them does
- `stream` only: update CPU time median and max (`upd med`, `upd max`), and kB uploaded per frame

Compare the methods at equal triangle count. Equal triangles don't mean equal quality: compare the error, and the frames that `--dump-dir` writes (PPM, one per terrain/method/parameter/path). `tess` and `clip` read the whole height field from one texture; only `stream` updates levels while moving.

```sh
terrain_bench [--methods tess,clip,stream] [--upload pbo|direct|pbo,direct]
              [--scenarios drive,fly] [--res full|full,tiny]
              [--terrain hills,flat,ridges,terraces,fins|all]
              [--tess-k 4,8,16,32,64] [--clip-n 32,64,128,256] [--dem 8192] [--view-dist 3000]
              [--speed-kmh 100] [--warmup 30] [--frames 300] [--error-frames 4] [--csv FILE]
              [--dump-dir DIR] [--loop SECONDS] [--platform auto|surfaceless|default]
```

`--loop S` keeps rendering only the first method/parameter/scenario/resolution for S seconds, so a profiler can capture it. Frames carry a debug group, e.g. `tess 32 drive`.

## Host build and test

Needs CMake ≥ 3.21, a C++17 compiler, pkg-config, and EGL + GLESv2 with headers.

```sh
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
```

## On the board, from Ubuntu 24.04 with podman

Everything runs in `gfp-dev`, a podman container on top of an Ubuntu 24.04 image (`BASE`; e.g. your team's build container, default plain `ubuntu:noble`). It adds an ssh client, EGL/GLES with Mesa for the host tests, matplotlib, and the build tools if the base lacks them. The TI SDK and the PowerVR tools are installed on the host into the mounted workspace:

```
~/workspace/                                  /workspace in the container
├── ti/ti-processor-sdk-linux-j784s4-evm-11_02_01_03/   TI SDK (holds linux-devkit/)
├── ti/pvr-tools/                             PowerVR tools
└── gles-frame-profiler/                      this project: board.conf, .board/ (ssh key), results/
```

### Host steps (once)

1. **The image**, from this project:

   ```sh
   podman build --build-arg BASE=<ubuntu-24.04-image> -t gfp-dev -f container/Containerfile container
   ```

   It runs as `GFP_USER` (default `default`, uid/gid 1001; `--build-arg GFP_USER/GFP_UID/GFP_GID`). If the base already has that user, its uid/gid must match. `container/run.sh` maps your host user to it (`GFP_UID`/`GFP_GID` in the environment if not 1001).

2. **TI SDK:** download the Processor SDK Linux installer for the J784S4, version 11.02.01.03 (`ti-processor-sdk-linux-…-Linux-x86-Install.bin`) from TI. Run it and install under `~/workspace/ti/`:

   ```sh
   chmod +x ti-processor-sdk-linux-*-Install.bin && ./ti-processor-sdk-linux-*-Install.bin
   ls ~/workspace/ti/ti-processor-sdk-linux-*/linux-devkit/environment-setup-*      # check
   ```

   The installer writes its install path into the devkit. Don't move the SDK afterwards: `container/run.sh` mounts the workspace at that host path too, so the path stays valid in the container.

3. **PowerVR tools:** download them for Linux from Imagination's developer site and install or unpack them under `~/workspace/ti/pvr-tools/`.
   - **PVRTune** runs on the host desktop, not in the container.
   - **PVRPerfServer** runs on the board; use the `Linux_armv8_64` build:

     ```sh
     find ~/workspace/ti/pvr-tools -path '*Linux_armv8_64*' -name 'PVRPerfServer*'
     ```

   - Enter that path, as the container sees it (`/workspace/ti/pvr-tools/…`), as `PVR_PERFSERVER` in `board.conf`.
   - If PVRTune can't connect, the usual cause is a PVRPerfServer that doesn't match the board's GPU driver (`dmesg | grep pvr` on the board).

### Board link

The container uses the host's network (`--network host`), so it reaches the board the way the host does. Pick one setup:

- **Board on a LAN with DHCP:** read its address on the board's serial console (`ip -4 addr show`).
- **Direct cable, the host hands out the address** (no change on the board). `<nic>` is the host port the cable is in (`ip link`):

  ```sh
  nmcli connection add type ethernet ifname <nic> con-name board-link ipv4.method shared ipv6.method ignore
  nmcli connection up board-link            # host 10.42.0.1, board gets 10.42.0.x over DHCP
  ip neigh show dev <nic>                   # the board's address, once it has booted
  ```

- **Direct cable, fixed addresses:**
  - On the host: `nmcli connection add type ethernet ifname <nic> con-name board-link ipv4.method manual ipv4.addresses 192.168.50.1/24 ipv6.method ignore`, then `nmcli connection up board-link`.
  - On the board's console: `ip addr add 192.168.50.2/24 dev eth0`, which lasts until reboot. To keep it, use the network setup of the board's image.

Then enter the address in `board.conf`:

```sh
cp board.conf.example board.conf          # set BOARD_IP; BOARD_USER, BOARD_SSH_PORT, SDK_DIR, PVR_PERFSERVER
container/run.sh bash -c 'cd /workspace/gles-frame-profiler && tools/board_ssh.sh uname -a'
```

The first ssh creates a key for the board in `.board/` and installs it there. That asks once for the board's password; TI images use root with an empty password, so just press Enter. Every value in `board.conf` can also come from the environment, e.g. `BOARD_IP=10.42.0.37 tools/board_run.sh`.

### Run

```sh
container/run.sh                          # a shell in gfp-dev; then:
cd /workspace/gles-frame-profiler
tools/board_run.sh                        # extra arguments go to terrain_bench
python3 tools/plot_bench.py results/<date-time>/bench.csv
```

`board_run.sh` does the following:
1. Cross-builds both tools with the SDK into `build/target/`.
2. Copies them, plus PVRPerfServer if configured, to `/tmp/gles-frame-profiler/` on the board.
3. Runs the probe, then the full benchmark on all terrains (`--terrain all`; tens of minutes).
4. Fetches into `results/<date-time>/`: `board.txt`, `probe.txt`, `bench.txt`, `bench.csv` and the frame dumps (about 1 MB each).

`plot_bench.py` writes `bench.png`: one row per terrain: frame time (and GPU time) against triangles per path and resolution, then the error p95 per path, then the stream update time per path.

For steady numbers, stop the board's compositor while measuring, if it runs one (`tools/board_ssh.sh systemctl stop weston`).

**PVRTune:**
1. Start the server on the board, in one terminal: `tools/board_ssh.sh /tmp/gles-frame-profiler/PVRPerfServer*`.
2. Run one combination in a loop, in a second terminal:

   ```sh
   tools/board_ssh.sh /tmp/gles-frame-profiler/terrain_bench --methods tess --tess-k 32 --scenarios drive --res full --loop 60
   ```

3. Connect PVRTune on the host desktop to `BOARD_IP`.
