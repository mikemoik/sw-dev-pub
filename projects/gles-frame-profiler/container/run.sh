#!/usr/bin/env bash
# Start a gfp-dev shell (or run a command in it).
#   ~/workspace is mounted on /workspace and also on its own host path, because
#   the TI SDK installed there on the host has absolute host paths baked in.
#   --network host: the container reaches the board the way the host does.
#
# usage: container/run.sh [command...]      WORKSPACE (default ~/workspace), IMAGE (default gfp-dev)
set -euo pipefail
ws=$(realpath "${WORKSPACE:-$HOME/workspace}")
uid=${GFP_UID:-1001}
gid=${GFP_GID:-1001}
tty=()
[[ -t 0 ]] && tty=(-it)
exec podman run --rm "${tty[@]}" --http-proxy=false --network host \
    --userns="keep-id:uid=$uid,gid=$gid" \
    -v "$ws:/workspace:Z" -v "$ws:$ws" \
    "${IMAGE:-gfp-dev}" "$@"
