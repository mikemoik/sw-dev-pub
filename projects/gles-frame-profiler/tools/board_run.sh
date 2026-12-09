#!/usr/bin/env bash
# Cross-build gles_probe + terrain_bench with the TI SDK (Yocto devkit), run both on the board of
# board.conf over ssh, and fetch the results to results/<date-time>/.
#
# usage: tools/board_run.sh [terrain_bench options...]
set -euo pipefail
source "$(dirname "$0")/board_env.sh"
here=$gfp_root

sdk=${SDK_DIR:-}
if [[ -z $sdk ]]; then
    for d in "$HOME"/ti-processor-sdk-linux-* /workspace/ti/ti-processor-sdk-linux-*; do
        [[ -d $d/linux-devkit ]] && { sdk=$d; break; }
    done
fi
build=$here/build/target
if [[ $sdk == native ]]; then
    echo "SDK: none, native build"
    cmake -S "$here" -B "$build" -DCMAKE_BUILD_TYPE=Release -DGFP_BUILD_TESTS=OFF >/dev/null
    cmake --build "$build" -j "$(nproc)"
else
    env_script=$(ls "$sdk"/linux-devkit/environment-setup-* 2>/dev/null | head -n 1 || true)
    [[ -n $env_script ]] || { echo "no TI SDK found: set SDK_DIR in board.conf (the dir holding linux-devkit/)" >&2; exit 1; }
    echo "SDK: $env_script"
    (
        unset LD_LIBRARY_PATH  # the container's libraries must not reach the SDK's own tools
        set +u                 # the SDK's environment script reads unset variables
        # shellcheck disable=SC1090
        source "$env_script"
        toolchain=()
        [[ -n ${OE_CMAKE_TOOLCHAIN_FILE:-} ]] && toolchain=(-DCMAKE_TOOLCHAIN_FILE="$OE_CMAKE_TOOLCHAIN_FILE")
        cmake -S "$here" -B "$build" -DCMAKE_BUILD_TYPE=Release -DGFP_BUILD_TESTS=OFF "${toolchain[@]}" >/dev/null
        cmake --build "$build" -j "$(nproc)"
    )
fi

board_key
out=$here/results/$(date +%Y%m%d-%H%M%S)
mkdir -p "$out"
remote=/tmp/gles-frame-profiler
board_ssh "rm -rf $remote && mkdir -p $remote"
board_scp "$build/gles_probe" "$build/terrain_bench" "board:$remote/"
if [[ -n ${PVR_PERFSERVER:-} ]]; then
    board_scp "$PVR_PERFSERVER" "board:$remote/"
    echo "PVRPerfServer copied to $remote/ on the board"
fi
board_ssh 'uname -a; cat /proc/version; ls /sys/class/devfreq 2>/dev/null; pgrep -a weston || true' > "$out/board.txt"
echo "== gles_probe"
board_ssh "$remote/gles_probe" | tee "$out/probe.txt"
echo "== terrain_bench (several minutes)"
board_ssh "cd $remote && ./terrain_bench --csv bench.csv --dump-dir . --terrain all $*" | tee "$out/bench.txt"
board_scp "board:$remote/bench.csv" "$out/"
board_scp "board:$remote/*.ppm" "$out/" 2>/dev/null || true
echo "results: $out"
