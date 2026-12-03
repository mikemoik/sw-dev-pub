#!/usr/bin/env bash
# ssh to the board of board.conf, e.g. tools/board_ssh.sh /tmp/gles-frame-profiler/terrain_bench --help
set -euo pipefail
source "$(dirname "$0")/board_env.sh"
board_key
board_ssh "$@"
