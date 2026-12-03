#!/usr/bin/env bash
# Cross-build gles_probe + terrain_bench with a Yocto-style SDK (e.g. TI Processor SDK Linux),
# run both on the board over ssh, and fetch the results to results/<date-time>/.
#
# usage: tools/board_run.sh <user@board> [terrain_bench options...]
#   SDK_DIR  SDK install dir holding linux-devkit/ (default: the first ~/ti-processor-sdk-linux-*)
set -euo pipefail

board=${1:?usage: tools/board_run.sh <user@board> [terrain_bench options...]}
shift
here=$(cd "$(dirname "$0")/.." && pwd)

sdk=${SDK_DIR:-}
if [[ -z $sdk ]]; then
    for d in "$HOME"/ti-processor-sdk-linux-*; do
        [[ -d $d/linux-devkit ]] && { sdk=$d; break; }
    done
fi
env_script=$(ls "$sdk"/linux-devkit/environment-setup-* 2>/dev/null | head -n 1 || true)
[[ -n $env_script ]] || { echo "no SDK found: set SDK_DIR to the dir that holds linux-devkit/" >&2; exit 1; }
echo "SDK: $env_script"

build=$here/build/target
(
    set +u  # the SDK's environment script reads unset variables
    # shellcheck disable=SC1090
    source "$env_script"
    toolchain=()
    [[ -n ${OE_CMAKE_TOOLCHAIN_FILE:-} ]] && toolchain=(-DCMAKE_TOOLCHAIN_FILE="$OE_CMAKE_TOOLCHAIN_FILE")
    cmake -S "$here" -B "$build" -DCMAKE_BUILD_TYPE=Release -DGFP_BUILD_TESTS=OFF "${toolchain[@]}"
    cmake --build "$build" -j "$(nproc)"
)

out=$here/results/$(date +%Y%m%d-%H%M%S)
mkdir -p "$out"
remote=/tmp/gles-frame-profiler
ssh "$board" "rm -rf $remote && mkdir -p $remote"
scp -q "$build/gles_probe" "$build/terrain_bench" "$board:$remote/"
ssh "$board" 'uname -a; cat /proc/version; ls /sys/class/devfreq 2>/dev/null; pgrep -a weston || true' > "$out/board.txt"
echo "== gles_probe"
ssh "$board" "$remote/gles_probe" | tee "$out/probe.txt"
echo "== terrain_bench (several minutes)"
ssh "$board" "cd $remote && ./terrain_bench --csv bench.csv --dump-dir . $*" | tee "$out/bench.txt"
scp -q "$board:$remote/bench.csv" "$board:$remote/*.ppm" "$out/"
echo "results: $out"
