#!/bin/bash
# recovery.sh - self-typing demo of crash recovery (~6 minutes).
#   ./screencast/recovery.sh             normal speed
#   SPEED=fast ./screencast/recovery.sh  quick run-through
# Start a screen recording (macOS: Cmd+Shift+5), run this, stop when it ends.
cd "$(dirname "$0")/.." || exit 1
IMG=screencast/recovery.img
source screencast/lib.sh

# =====================================================================
scene "Toy btrfs: crash recovery" \
      "Nothing that the last commits use is ever overwritten, so a crash at any" \
      "moment leaves a complete, consistent filesystem. This demo shows:" \
      "" \
      "  1  commit and crash: uncommitted work is lost, the rest is intact" \
      "  2  deleting a file that is still OPEN (orphans), then crashing" \
      "  3  a deleted file's blocks are not reused until it is safe" \
      "  4  a corrupted superblock: mount uses the mirror copy" \
      "  5  backup roots: mount an older commit, survive a damaged one" \
      "  6  crash test: crash at EVERY disk write of an operation"

note "build everything"
term "make clean >/dev/null && make -s && echo build OK"
term "rm -f $IMG"

# =====================================================================
scene "1. Commit, then crash" "commit makes the current state durable; 'crash' quits without committing."
shell_start
cmd "write notes.txt saved version"
cmd "commit"
cmd "write notes.txt unsaved edit"
cmd "write draft.txt never committed"
cmd "ls"
say "power loss: nothing since the last commit reaches the superblock"
cmd "crash"
shell_end
note "restart: mount reads the newest valid superblock"
shell_start
cmd "ls"
cmd "cat notes.txt"
cmd "check"
cmd "exit"
shell_end

# =====================================================================
scene "2. Deleting a file that is still open (orphans)" \
      "POSIX rule: an open file keeps its data after it is deleted, until the last close." \
      "The inode is marked ORPHAN in the tree; if we crash first, mount frees it."
shell_start
cmd "write report.txt quarterly numbers"
cmd "open report.txt"
cmd "rm report.txt"
cmd "ls"
say "the name is gone, but the open descriptor still reads the data"
cmd "read 0"
cmd "info"
say "commit with the orphan on disk, then crash before it is closed"
cmd "commit"
cmd "crash"
shell_end
note "restart: mount finds the orphan and frees its blocks"
shell_start
cmd "info"
say "and the normal case: the last close frees an orphan immediately"
cmd "write tmp.log scratch"
cmd "open tmp.log"
cmd "rm tmp.log"
cmd "close 0"
cmd "check"
cmd "exit"
shell_end

# =====================================================================
scene "3. A deleted file's blocks are not reused too early" \
      "After a commit, delete a file and write lots of new data. If those new writes" \
      "reused the deleted file's blocks, a crash would corrupt the committed version."
shell_start
cmd "fill thesis.pdf 32 T"
cmd "commit"
cmd "rm thesis.pdf"
cmd "fill a.bin 64 a"
cmd "fill b.bin 64 b"
cmd "fill c.bin 64 c"
cmd "crash"
shell_end
note "restart: the committed thesis.pdf is back, intact"
shell_start
cmd "ls"
cmd "blocks thesis.pdf"
cmd "check"
cmd "exit"
shell_end

# =====================================================================
scene "4. Corrupted superblock -> mirror" \
      "The superblock is stored twice (blocks 1 and 2), each with a CRC32 checksum."
shell_start
cmd "corrupt-sb"
cmd "crash"
shell_end
shell_start
cmd "ls"
say "the next commit rewrites both copies, repairing the primary"
cmd "exit"
shell_end

# =====================================================================
scene "5. Backup roots" \
      "The superblock lists the last 4 commits, each with checksummed tables." \
      "Their blocks are protected, so any of them can be mounted."
shell_start
cmd "write status.txt version A"
cmd "commit"
cmd "write status.txt version B"
cmd "commit"
cmd "write status.txt version C"
cmd "commit"
cmd "roots"
cmd "crash"
shell_end
note "mount the commit 2 before the newest (like btrfs -o usebackuproot)"
shell_start "--backup 2"
cmd "cat status.txt"
cmd "roots"
cmd "crash"
shell_end
note "now damage the newest commit's tables"
shell_start
cmd "corrupt-root"
cmd "roots"
cmd "crash"
shell_end
note "restart: the damaged root fails its checksum, mount falls back one commit"
shell_start
cmd "cat status.txt"
cmd "roots"
cmd "check"
cmd "exit"
shell_end

# =====================================================================
scene "6. Crash at EVERY disk write" \
      "A fault-injection disk loses power at write k, for every k of an operation" \
      "(edit, delete, add a file, take/delete checkpoints, delete an open file, commit)." \
      "Torn: only the first 64 bytes of the fatal write reach the disk."
term "./build/crash-test -v | head -8"
note "... every tree/data write: old state. The interesting part is the commit:"
term "./build/crash-test -v | grep -E 'write (59|6[0-3]) |TORN'"
term "./build/crash-test | tail -2"

# =====================================================================
scene "Recap" \
      "  commit / crash        last commit always comes back, check: OK" \
      "  orphans               deleted-while-open files: kept until close, freed at mount" \
      "  no early reuse        blocks of recent commits are never overwritten" \
      "  superblock mirror     corrupted primary -> mirror" \
      "  backup roots          --backup N, and fallback past a damaged commit" \
      "  crash test            128 crash points: always exactly old or new state"
sleep "$READ"; sleep "$READ"
rm -f "$IMG"
