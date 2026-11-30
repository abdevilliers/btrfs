# lib.sh - helpers for the self-typing screencasts (sourced, not run).
# Set IMG before sourcing. SPEED=fast skips the pauses.
if [ "$SPEED" = fast ]; then CHAR=0; STEP=0.3; READ=0; else CHAR=0.035; STEP=1.3; READ=2.5; fi
FIFO=$(mktemp -u /tmp/btrfs-screencast.XXXXXX)
bold=$'\e[1m'; cyan=$'\e[36m'; yellow=$'\e[33m'; dim=$'\e[2m'; off=$'\e[0m'

typeit() { local s=$1; for ((i = 0; i < ${#s}; i++)); do printf '%s' "${s:i:1}"; sleep "$CHAR"; done; }

scene() {   # title card: scene "Title" "line" "line" ...
    sleep "$READ"; clear 2>/dev/null || printf '\n\n'
    printf '\n%s%s══════════════════════════════════════════════════════════%s\n' "$bold" "$cyan" "$off"
    printf '%s%s  %s%s\n' "$bold" "$cyan" "$1" "$off"
    printf '%s%s══════════════════════════════════════════════════════════%s\n' "$bold" "$cyan" "$off"
    shift
    for line in "$@"; do printf '  %s\n' "$line"; done
    echo; sleep "$READ"; sleep "$READ"
}

note() { printf '\n%s# %s%s\n' "$yellow" "$1" "$off"; sleep "$READ"; }

term() {    # type and run a command in the normal terminal
    printf '%s$%s ' "$bold" "$off"; typeit "$1"; echo; sleep 0.4
    eval "$1"; sleep "$STEP"
}

shell_start() {   # shell_start [extra args]  - start btrfs-shell on $IMG
    printf '%s$%s ' "$bold" "$off"; typeit "./build/btrfs-shell $IMG${1:+ $1}"; echo
    rm -f "$FIFO"; mkfifo "$FIFO"
    # shellcheck disable=SC2086
    ./build/btrfs-shell "$IMG" $1 < "$FIFO" &
    SHELL_PID=$!
    exec 3> "$FIFO"
    sleep 1
}
cmd() { typeit "$1"; echo; printf '%s\n' "$1" >&3; sleep "$STEP"; }
say() { printf '%s# %s%s\n' "$dim" "$1" "$off"; sleep "$READ"; printf 'btrfs> '; }
shell_end() { exec 3>&-; wait "$SHELL_PID" 2>/dev/null; rm -f "$FIFO"; sleep "$STEP"; }

trap 'exec 3>&- 2>/dev/null; rm -f "$FIFO"' EXIT
