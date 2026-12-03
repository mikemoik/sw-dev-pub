# Sourced by tools/board_*.sh: board access from board.conf (values from the environment win).
# Sets: gfp_root, board, board_state; functions board_ssh, board_scp, board_key.
gfp_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
board_conf=${GFP_BOARD_CONF:-$gfp_root/board.conf}
if [[ -f $board_conf ]]; then
    _env_ip=${BOARD_IP:-} _env_user=${BOARD_USER:-} _env_port=${BOARD_SSH_PORT:-}
    _env_sdk=${SDK_DIR:-} _env_pvr=${PVR_PERFSERVER:-}
    # shellcheck disable=SC1090
    source "$board_conf"
    BOARD_IP=${_env_ip:-${BOARD_IP:-}} BOARD_USER=${_env_user:-${BOARD_USER:-}}
    BOARD_SSH_PORT=${_env_port:-${BOARD_SSH_PORT:-}} SDK_DIR=${_env_sdk:-${SDK_DIR:-}}
    PVR_PERFSERVER=${_env_pvr:-${PVR_PERFSERVER:-}}
fi
[[ -n ${BOARD_IP:-} ]] || { echo "BOARD_IP not set: cp board.conf.example board.conf and edit it" >&2; exit 1; }
BOARD_USER=${BOARD_USER:-root}
BOARD_SSH_PORT=${BOARD_SSH_PORT:-22}
board=$BOARD_USER@$BOARD_IP
board_state=$gfp_root/.board  # the board's own ssh key + known_hosts
mkdir -p "$board_state"
_ssh_common=(-i "$board_state/id_ed25519" -o "UserKnownHostsFile=$board_state/known_hosts"
             -o StrictHostKeyChecking=accept-new -o ConnectTimeout=5)

board_ssh() { ssh -p "$BOARD_SSH_PORT" "${_ssh_common[@]}" "$board" "$@"; }
# board_scp <scp args with "board:" for the board side>
board_scp() {
    local args=() a
    for a in "$@"; do args+=("${a/#board:/$board:}"); done
    scp -q -P "$BOARD_SSH_PORT" "${_ssh_common[@]}" "${args[@]}"
}
# A key of its own for the board, installed once (asks for the board's password; TI images: root
# with an empty password, just press Enter).
board_key() {
    [[ -f $board_state/id_ed25519 ]] || ssh-keygen -q -t ed25519 -N '' -C gles-frame-profiler -f "$board_state/id_ed25519"
    if ! ssh -p "$BOARD_SSH_PORT" "${_ssh_common[@]}" -o BatchMode=yes "$board" true 2>/dev/null; then
        echo "installing the ssh key on $board (once)"
        ssh-copy-id -i "$board_state/id_ed25519.pub" -p "$BOARD_SSH_PORT" \
            -o "UserKnownHostsFile=$board_state/known_hosts" -o StrictHostKeyChecking=accept-new "$board"
    fi
}
