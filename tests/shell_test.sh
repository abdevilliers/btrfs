#!/bin/sh
# End-to-end test: drive build/btrfs-shell on a real disk file, including
# crashes and restarts, and check its output for every checkpoint kind.
SHELL_BIN=./build/btrfs-shell
IMG=build/shell_test.img
fails=0
rm -f "$IMG"

run() { printf '%b' "$1" | $SHELL_BIN "$IMG"; }
expect() {   # expect <output> <text> <description>
    if printf '%s' "$1" | grep -qF -- "$2"; then echo "  ok   $3"
    else echo "  FAIL $3 (missing: $2)"; fails=$((fails + 1)); fi
}

echo "shell end-to-end: every checkpoint kind on a file disk"

# session 1: manual + auto + pre/post, then exit (commit)
out=$(run 'write notes.txt v1\ncheckpoint base\nauto 2\ncommit\nwrite notes.txt v2\ncommit\nwrite notes.txt v3\ncommit\nwrite notes.txt v4\npre\nwrite notes.txt v5 risky\nappend notes.txt  +more\nwrite extra.txt hi\nmv extra.txt e2.txt\npost 5\ncheckpoints\ncheck\nauto off\nexit\n')
expect "$out" "checkpoint 'base' created (0 blocks copied)" "manual checkpoint takes 0 blocks"
expect "$out" "AUTO checkpoint 2 taken"              "auto checkpoint on commit"
expect "$out" "AUTO checkpoint 4 taken"              "auto checkpoint on later commit"
expect "$out" "PRE checkpoint 5 taken"               "pre checkpoint"
expect "$out" "POST checkpoint 6 taken (pair 5..6)"  "post checkpoint linked to pre"
expect "$out" "~ modified notes.txt"                 "post prints modified file"
expect "$out" "+ added    e2.txt"                    "post prints added (renamed) file"
expect "$out" "-> post 6"                            "listing shows pre -> post link"
expect "$out" "<- pre 5"                             "listing shows post <- pre link"
if printf '%s' "$out" | grep -q 'auto-2 '; then echo "  FAIL retention keeps newest 2 only"; fails=$((fails+1)); else echo "  ok   retention removed auto-2"; fi
expect "$out" "check: OK"                            "refcounts correct"

# session 2: after restart everything is back; undo, diff, rollback N
out=$(run 'checkpoints\ncat notes.txt\ndiff base\nundo 5\ncat notes.txt\nls\nrollback 1\ncat notes.txt\nrollback 5\ncat notes.txt\nrollback 2\ncat notes.txt\ncheck\ncommit\ncrash\n')
expect "$out" "mounted $IMG: generation"             "remount after exit"
expect "$out" "post-6        <- pre 5"             "pre/post pair persisted"
expect "$out" "v5 risky +more"                       "live state persisted"
expect "$out" "+ added    e2.txt"                    "diff vs live"
expect "$out" "operation undone"                     "undo to pre"
expect "$out" "live filesystem is now checkpoint 5 back" "rollback 5 back"
expect "$out" "check: OK"                            "refcounts correct after rollbacks"

# session 3: state after "rollback 2" + commit survived the crash
out=$(run 'cat notes.txt\nckpt-cat base notes.txt\nckpt-rm-kind auto\nckpt-rm 5\ncheckpoints\nrollback-drop 2\ncheckpoints\ncheck\ncrash\n')
expect "$out" "btrfs> v4"                            "committed rollback survived crash (2 back = pre = v4)"
expect "$out" "btrfs> v1"                            "read a file inside a checkpoint"
expect "$out" "deleted 2 auto checkpoint(s)"         "delete all of one kind"
expect "$out" "deleted"                              "delete by id"
expect "$out" "check: OK"                            "refcounts correct after deletes"

rm -f "$IMG"
if [ $fails -eq 0 ]; then echo "shell test passed"; else echo "$fails shell check(s) FAILED"; exit 1; fi
