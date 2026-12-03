# gles-frame-profiler

In-app CPU + GPU frame profiling for GLES 3 / EGL applications on Linux. Its job is to show where frame time goes: CPU work, GPU passes, or waiting on sync. It complements the GPU vendor's profiler (e.g. PVRTune on PowerVR), which answers why a pass is slow. For now the project holds only the probe; the library follows once the probe has shown which GPU timing method the target driver supports.

**Owner:** swdevos · **Status:** probe only, tested on the host (NVIDIA, Mesa llvmpipe) · **Version:** 0.0.1 (C++17) · **License:** MIT (repo root)

## gles_probe

Opens an off-screen GLES 3 context and prints the driver identity, the EGL/GL extensions and the GPU clocks from devfreq. Then it tests how well each GPU timing method works and what hardware tessellation costs. The timing methods time a calibrated render pass (clear + full-screen fragment loop) of n and 4n iterations:

| | Method | Needs |
|---|---|---|
| A | `glFinish` around the pass, CPU clock (reference, stalls) | — |
| B | timer queries: elapsed time and GPU timestamps, plus which CPU clock they follow | `GL_EXT_disjoint_timer_query` |
| C | EGL fence after the pass, a waiter thread stamps the wake-up | `EGL_KHR_fence_sync` |
| D | native fence fd, kernel signal timestamp (`SYNC_IOC_FILE_INFO`) | `EGL_ANDROID_native_fence_sync` |

A method works if its times match A and the 4n/n ratio is near 4. C and D also time pass 4n right after pass n, as the difference of the two signal times. The summary names the best method.

**E: tessellation.** Uses GLES 3.2 core, `GL_EXT_tessellation_shader` or `GL_OES_tessellation_shader`. It draws 16×16 quad patches tessellated at levels 1, 2, 4, … up to 64, against an indexed grid with the same triangle count. Both displace the same height texture and use depth test and a trivial fragment shader. Each is timed with `glFinish` at 1920×1080 and at 64×36, where nearly only the geometry work is left. `generated` is the triangle count that `GL_PRIMITIVES_GENERATED` reports for the tessellated draw. A tess/mesh ratio near 1 means tessellation costs no more than a ready-made mesh; a ratio that grows with the level points to emulation or a geometry bottleneck. Exit code 0 means the report was written; 77 means no GLES 3 context.

```sh
gles_probe [--platform auto|surfaceless|default] [--size N] [--reps N] [--target-ms T] [--no-lists]
           [--no-tess] [--tess-max-level L]
```

## Build

Needs CMake ≥ 3.21, pkg-config, and EGL + GLESv2 with headers.

Host (tests run the probe on the host's GPU and on Mesa llvmpipe):

```sh
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
```

Target, cross-compiled with a Yocto-style SDK (e.g. TI Processor SDK Linux):

```sh
source <sdk>/linux-devkit/environment-setup-*
cmake -B build/target -DCMAKE_BUILD_TYPE=Release -DGFP_BUILD_TESTS=OFF && cmake --build build/target
scp build/target/gles_probe root@<board>:/tmp/ && ssh root@<board> /tmp/gles_probe > probe.txt
```
