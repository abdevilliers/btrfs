#!/bin/bash
# screencast.sh - plays a self-typing demo of every kind of checkpoint.
#
#   ./screencast/screencast.sh            normal speed (~6 minutes)
#   SPEED=fast ./screencast/screencast.sh quick run-through, no pauses
#
# Start a screen recording (macOS: Cmd+Shift+5), run this, stop when it ends.
cd "$(dirname "$0")/.." || exit 1

if [ "$SPEED" = fast ]; then CHAR=0; STEP=0.3; READ=0; else CHAR=0.035; STEP=1.3; READ=2.5; fi
IMG=screencast/demo.img
FIFO=$(mktemp -u /tmp/btrfs-screencast.XXXXXX)

bold=$'\e[1m'; cyan=$'\e[36m'; yellow=$'\e[33m'; dim=$'\e[2m'; off=$'\e[0m'

typeit() { local s=$1; for ((i = 0; i < ${#s}; i++)); do printf '%s' "${s:i:1}"; sleep "$CHAR"; done; }

scene() {   # big title card between scenes
    sleep "$READ"; clear 2>/dev/null || printf "\n\n"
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

# --- driving the interactive btrfs shell ---
shell_start() {
    printf '%s$%s ' "$bold" "$off"; typeit "./build/btrfs-shell $IMG"; echo
    rm -f "$FIFO"; mkfifo "$FIFO"
    ./build/btrfs-shell "$IMG" < "$FIFO" &
    SHELL_PID=$!
    exec 3> "$FIFO"
    sleep 1
}
cmd() {     # type a command at the btrfs> prompt (the shell printed it already)
    typeit "$1"; echo
    printf '%s\n' "$1" >&3
    sleep "$STEP"
}
say() {     # a caption while inside the shell, shown as a dim comment line
    printf '%s# %s%s\n' "$dim" "$1" "$off"; sleep "$READ"; printf 'btrfs> '
}
shell_end() { exec 3>&-; wait "$SHELL_PID" 2>/dev/null; rm -f "$FIFO"; sleep "$STEP"; }

trap 'exec 3>&- 2>/dev/null; rm -f "$FIFO"' EXIT

# =====================================================================
scene "Toy btrfs: checkpoints" \
      "A copy-on-write filesystem in C. A checkpoint is a read-only copy of the" \
      "whole filesystem that costs 0 blocks to take. Four kinds:" \
      "" \
      "  manual    named by you" \
      "  auto      taken on every commit, only the newest N are kept" \
      "  pre/post  taken around an operation: see what it changed, undo it" \
      "" \
      "plus: roll back to ANY checkpoint N back, and checkpoints survive crashes."

note "build everything and run the test suite"
term "make clean >/dev/null && make -s && echo build OK"
term "make test 2>&1 | grep -E 'passed|FAIL'"
term "rm -f $IMG"

# =====================================================================
scene "1. MANUAL checkpoints" "You choose when to take one and what to call it."
shell_start
cmd "write essay.txt first draft"
say "take a checkpoint called 'draft' - note: 0 blocks copied"
cmd "checkpoint draft"
cmd "write essay.txt polished final version"
cmd "write refs.txt bibliography"
cmd "checkpoint final"
cmd "checkpoints"
say "now mess up the live filesystem"
cmd "rm refs.txt"
cmd "write essay.txt oops, overwritten by mistake"
cmd "ls"
say "checkpoints are read-only copies: read old versions without rolling back"
cmd "ckpt-cat draft essay.txt"
cmd "ckpt-ls final"
say "restore everything from 'final'"
cmd "rollback-to final"
cmd "ls"
cmd "cat essay.txt"
cmd "exit"
shell_end

# =====================================================================
scene "2. AUTO checkpoints" "One is taken on every commit; retention keeps only the newest 3." \
      "Manual checkpoints are never removed by the cleanup."
shell_start
cmd "auto 3"
cmd "write game.sav save 1"
cmd "commit"
cmd "write game.sav save 2"
cmd "commit"
cmd "write game.sav save 3"
cmd "commit"
say "4th commit: the oldest auto checkpoint (auto-3) is removed automatically"
cmd "write game.sav save 4"
cmd "commit"
cmd "checkpoints"
cmd "ckpt-cat auto-4 game.sav"
cmd "auto off"
cmd "exit"
shell_end

# =====================================================================
scene "3. PRE / POST checkpoints" "Taken just before and just after an operation, and linked together." \
      "The pair shows exactly what the operation changed, and lets you undo it."
shell_start
say "PRE checkpoint before a risky 'upgrade' (it prints its id: 7)"
cmd "pre"
cmd "write config port=8080 tls=on"
cmd "write migrate.sql ALTER TABLE users"
cmd "rm game.sav"
say "POST checkpoint, linked to PRE 7 - it prints what changed"
cmd "post 7"
cmd "checkpoints"
say "the upgrade was a mistake: undo it"
cmd "undo 7"
cmd "ls"
cmd "cat game.sav"
say "changed our mind again: redo = roll back to the POST checkpoint"
cmd "rollback-to post-8"
cmd "ls"
cmd "diff 7"
cmd "exit"
shell_end

# =====================================================================
scene "4. ROLLBACK N checkpoints back" "Not just the last one: any checkpoint, of any kind." \
      "1 back = newest. Newer checkpoints are kept, so you can go forward again."
shell_start
cmd "checkpoints"
say "go 6 back: the 'final' manual checkpoint"
cmd "rollback 6"
cmd "cat essay.txt"
say "go 7 back: the very first checkpoint, 'draft'"
cmd "rollback 7"
cmd "cat essay.txt"
say "forward again: 3 back = the newest auto checkpoint"
cmd "rollback 3"
cmd "cat game.sav"
say "rollback-drop: go 3 back AND delete the checkpoints newer than it"
cmd "rollback-drop 3"
cmd "checkpoints"
cmd "check"
cmd "exit"
shell_end

# =====================================================================
scene "5. Checkpoints survive a crash" "Everything up to the last commit comes back after a crash;" \
      "changes made after it are gone, so the filesystem is always consistent."
shell_start
cmd "commit"
say "after the commit: change a file, add a checkpoint, delete one... then crash"
cmd "write game.sav NOT SAVED"
cmd "checkpoint temp"
cmd "ckpt-rm draft"
cmd "checkpoints"
cmd "crash"
shell_end
note "start the shell again: it mounts the last commit"
shell_start
cmd "checkpoints"
cmd "cat game.sav"
cmd "check"
cmd "exit"
shell_end

# =====================================================================
scene "Recap" \
      "  manual    checkpoint <name> · ckpt-cat · ckpt-ls · rollback-to" \
      "  auto      auto <keep> + commit · newest N kept" \
      "  pre/post  pre · post <id> · diff · undo <id>" \
      "  rollback  rollback <N> · rollback-drop <N>" \
      "  recovery  commit · crash · restart: all checkpoints come back" \
      "" \
      "Every refcount checked: 'check' and the test suite report no errors."
sleep "$READ"; sleep "$READ"
rm -f "$IMG"
