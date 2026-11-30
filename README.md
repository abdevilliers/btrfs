# Toy btrfs — a copy-on-write filesystem in C

**Team:** Christy George Joseph · Pruthu Gambhir · Arnav Sharma

A small, readable model of the **btrfs** filesystem written in C11. Like real
btrfs, it never overwrites data in place: every change is written to a new
block, and blocks are shared between versions using reference counts. On top
of that core we implemented three advanced features:

| Feature | In one line | btrfs equivalent |
|---|---|---|
| **Checkpointing** | Read-only copies of the whole filesystem (manual, auto, pre/post); roll back to *any* checkpoint N back, diff, undo | Snapshots (+ snapper-style kinds) |
| **Duplication** | Copy a file without copying its data; the copies split apart on write | `cp --reflink` |
| **Recovery** | Crash-safe commits; superblock mirror; backup roots of the last 4 commits; orphan cleanup for files deleted while open; tested by crashing at every disk write | Transaction commit, superblock mirrors, backup roots, orphan items |

All three are built on one mechanism: **shared blocks with reference counts**.

**Demo videos:** [checkpoints](screencast/checkpt_demo_video.mov) · [crash recovery](screencast/recovery_demo_video.mov)

---

## Contents

1. [Build and run](#1-build-and-run)
2. [Functionalities implemented](#2-functionalities-implemented)
3. [Functionalities not implemented, and why](#3-functionalities-not-implemented-and-why)
4. [Help received from outside the group](#4-help-received-from-outside-the-group)
5. [Contribution of each group member](#5-contribution-of-each-group-member)

---

## 1. Build and run

Requirements: a C11 compiler (`cc`/`clang`/`gcc`) and `make`. Tested on macOS.

```sh
make                                # build everything into build/
make test                           # unit tests + end-to-end shell test
make demo                           # narrated demo of every feature
make shell                          # interactive shell on disk.img (data persists)

./build/demo-checkpoints manual     # one narrated demo per kind of checkpoint
./build/demo-checkpoints auto       #   (add --pause to step through with Enter)
./build/demo-checkpoints prepost
./build/demo-checkpoints rollback
./build/demo-checkpoints persist
./build/demo-checkpoints all

./build/crash-test -v               # crash at every disk write of an operation
./screencast/screencast.sh          # self-typing screencast of all checkpoint kinds
./screencast/recovery.sh            # self-typing screencast of crash recovery
make clean
```

### Project layout

```
core/                       shared by every feature
  disk.h/.c                 abstract Disk + RAM disk + file-backed disk + fault disk
  allocator.h/.c            free space + reference count per block
  cowtree.h/.c              copy-on-write tree: page number -> block
  volume.h/.c               live tree + root table of checkpoints, fsck
  filesystem.h/.c           POSIX-style file API: inodes, dentries, file descriptors
  fs.h/.c                   whole-file helpers that work on any tree
features/
  checkpoint/               checkpoints: kinds, rollback N back, undo, diff
  duplication/              reflink copies of pages and files
  recovery/                 superblock + mirror, backup roots, commit, mount
tools/btrfs-shell.c         interactive shell
demo/                       demo.c (all features), demo_checkpoints.c (per kind)
tests/                      tests.c (unit), crash_test.c (crash at every write),
                            stress_test.c (random ops vs a model), shell_test.sh (end-to-end)
screencast/                 recording, self-typing demo script, VHS script
docs/DESIGN.md              data structures and algorithms in more depth
```

Each layer only calls the layer below it:
`features → fs → filesystem → volume → cowtree → allocator → disk`.

---

## 2. Functionalities implemented

### 2.1 On-disk layout

The disk is 1024 blocks of 4 KiB (4 MiB).

```
block 0      boot block (unused, as in btrfs)
block 1      superblock          magic, checksum, the last 4 commits ("backup roots")
block 2      superblock mirror   identical copy
block 3-12   5 slots (4 backup roots + 1 spare): root table (checkpoints) + reference-count table
block 13 ... tree nodes and data blocks, handed out by the allocator
```

Inside every tree (the live filesystem and each checkpoint):

```
page 0              inode table   15 inodes: ino, type, size, nlink, mode
page 1              dentry table  32 entries: name -> inode slot (one directory)
page 2 + i*16 + k   page k of the file in inode slot i (up to 64 KiB per file)
```

Because the inode and dentry tables are themselves pages of the tree, a
checkpoint of the tree captures file names, sizes and contents together.

### 2.2 Abstract disk — `core/disk.h`

A `Disk` is a base struct plus a method table (`read`, `write`, `flush`,
`destroy`). This is how an abstract type with several implementations is done
in C: a concrete disk puts `Disk` first in its own struct and fills in the table.

| Function | What it does |
|---|---|
| `ramdisk_create()` | A disk held in memory. Used by the tests and demos; its contents stay after a `Volume` is thrown away, which is how a crash is simulated. |
| `filedisk_open(path, &existed)` | A disk stored in a file, so data survives a real restart. Creates a 4 MiB file if it does not exist. |
| `disk_read / disk_write(d, blk, buf)` | Read or write one 4 KiB block; bounds-checked; counts reads and writes for statistics. |
| `disk_flush(d)` | Push writes to stable storage (`fflush` + `fsync` for the file disk). Recovery uses it to order writes. |
| `disk_destroy(d)` | Close and free the disk. |
| `faultdisk_create(inner)`, `faultdisk_arm(d, k, torn)` | A fault-injection disk for crash testing. It wraps another disk and "loses power" at write `k`: that write and all later ones never reach the inner disk. With `torn`, only the first 64 bytes of the fatal write land. |

### 2.3 Allocator (reference counts) — `core/allocator.h`

The equivalent of btrfs's extent tree. It keeps two numbers per block:

- `refs[b]`: how many parents (tree slots or checkpoint entries) point at block `b` now.
- `committed[b]`: nonzero if any of the **last 4 commits** (the backup roots) uses block `b`.

| Function | What it does |
|---|---|
| `alloc_block(a)` | Returns a free block with `refs = 1`. A block is free only if **both** counts are 0, so a block that a recent commit uses is never overwritten. This is what makes crash recovery work: after you delete a file, its blocks become reusable only once 4 newer commits exist. |
| `alloc_ref / alloc_unref(a, b)` | Add or remove one reference. |
| `alloc_refs(a, b)`, `alloc_is_committed(a, b)` | Read the counts (used by copy-on-write). |
| `alloc_commit(a)` | Records the current counts as the newest commit and forgets the oldest of the 4. |
| `alloc_table / alloc_load / alloc_protect` | Save and load the counts table; `alloc_protect` also protects an older commit's blocks (used by mount for the backup roots). |
| `alloc_used(a)` | Number of blocks in use (statistics). |

### 2.4 Copy-on-write tree — `core/cowtree.h`

The equivalent of a btrfs FS tree. It maps a page number (0–255) to a data
block. Each node is one block holding 4 child pointers; the tree is 4 levels
deep. A child of 0 means empty.

| Function | What it does |
|---|---|
| `cowtree_get(t, page)` | Walks from the root to the page's data block; returns 0 if the page was never written. |
| `cowtree_set(t, page, blk)` | Points a page at a new block. Walks **top-down**, applying the copy-on-write rule to every node on the path, and drops the page's old block. |
| `cowtree_drop(d, a, blk, level)` | Removes one reference to a subtree. Only if a block's count reaches 0 does it go on to its children, so dropping a tree frees exactly the blocks that no other tree uses. |
| `cowtree_visit(d, root, fn, ctx)` | Visits every block of a tree (used by the consistency check). |

**The copy-on-write rule** (`node_cow`, applied before changing a node):

| Situation | Action |
|---|---|
| `refs == 1` and not in the last commit | Change the node in place: only this tree can see it. |
| `refs > 1` (shared with a checkpoint or a copy) | Copy it. Each child gains a reference (the copy is a second parent); the original loses one. |
| `refs == 1` but in the last commit | Copy it too, so the committed version stays intact for recovery. |

### 2.5 Volume — `core/volume.h`

Holds the live (writable) tree, the root table of checkpoints, and the
generation number of the last commit.

| Function | What it does |
|---|---|
| `vol_create(disk)` / `vol_free(v)` | Create an empty in-memory volume / forget the in-memory state (the disk is untouched). |
| `vol_write_page(v, page, data)` | Writes the data to a **new** block, then `cowtree_set`. Data is never overwritten. |
| `vol_read_page(tree, page, buf)` | Reads a page from any tree (live or checkpoint); zeros if empty. |
| `vol_tree(v, root)` | A read-only view of any tree root. |
| `vol_check(v)` | A small **fsck**: recounts every reference from the live tree and all checkpoints and compares with the allocator. Returns the number of wrong counts (0 = healthy). Every test and demo checks this. |

### 2.6 Files: inodes, dentries and a POSIX-style API — `core/filesystem.h`

A flat directory of files, with names kept in dentries and metadata in
inodes, as in btrfs (DIR_ITEM → INODE_ITEM → file data). Inode numbers start
at **257**, as in btrfs. Open files are tracked in a file-descriptor table,
and the operations are also collected in a `FileOps` method table.

| Function | What it does |
|---|---|
| `bfopen(v, name, flags)` | Opens a file and returns a descriptor. Flags: `BF_O_RDONLY`, `BF_O_WRONLY`, `BF_O_RDWR`, `BF_O_CREAT` (create if missing: allocates an inode and a dentry), `BF_O_TRUNC` (empty the file), `BF_O_APPEND` (start writing at the end). |
| `bfcreat(v, name, mode)` | Same as `bfopen` with `WRONLY | CREAT | TRUNC`. |
| `bfread(fd, buf, n)` | Reads up to `n` bytes from the descriptor's offset, page by page; stops at end of file. |
| `bfwrite(fd, buf, n)` | Writes at the offset (or at the end with `APPEND`), page by page; partial pages keep their other bytes; the file grows up to 64 KiB. A page whose bytes do not change is not rewritten, so it stays shared with checkpoints. |
| `bflseek(fd, off, whence)` | Moves the offset: `BF_SEEK_SET`, `BF_SEEK_CUR`, `BF_SEEK_END`. |
| `bfrename(v, old, new)` | Renames by changing only the dentry; the inode and data stay. Replaces `new` if it exists. |
| `bfunlink(v, name)` | Removes the dentry and lowers `nlink`. When it reaches 0: if no descriptor has the file open, its pages and inode are freed; if it is still **open**, the inode is marked **orphan** and keeps its data (POSIX behaviour). |
| `bfclose(fd)` | Releases the descriptor. The last close of an orphan frees its data and inode. |
| `fs_orphan_cleanup(v)` | Frees every orphan that no descriptor has open. Called by mount (after a crash no file is open) and after a checkpoint rollback. |

Helpers in `core/fs.h` take a tree instead of a descriptor, so the **same code
reads the live filesystem or any checkpoint**: `fs_lookup`, `fs_list`,
`fs_read`, plus `fs_write` (replace a whole file, skipping unchanged pages)
and `fs_delete`.

### 2.7 Checkpointing — `features/checkpoint/checkpoint.h`

A checkpoint is one root-table entry pointing at a tree root. Taking one
copies **0 blocks**: the live root just gains a reference. Afterwards, the
copy-on-write rule sees `refs > 1` on the path of any change and copies only
that path, so a checkpoint costs space only for data that has changed since.

**Kinds of checkpoint** (all use the same mechanism; they differ in who
creates them and when they are deleted):

| Kind | Function | Purpose | Deleted |
|---|---|---|---|
| Manual | `ckpt_create(v, "name")` | A point you choose and name | By the user |
| Auto | `ckpt_auto(v, keep)` | A safety net taken on every commit (`auto <keep>` in the shell) | Automatically: only the newest `keep` are kept; manual ones are never touched |
| Pre | `ckpt_pre(v)` | The state just **before** a risky operation | By the user |
| Post | `ckpt_post(v, pre_id)` | The state just **after** it, linked to its pre | By the user (deleting one unlinks the other) |

**Operations:**

| Function | What it does |
|---|---|
| `ckpt_rollback_back(v, N, keep_newer)` | **Rolls back to the checkpoint N back** (1 = newest), across all kinds. Any checkpoint can be the target, not only the last one, and every N costs the same because each checkpoint is a complete tree, not a difference from the previous one. With `keep_newer = 1` the newer checkpoints stay, so you can roll forward again; with 0 they are deleted. |
| `ckpt_rollback(v, name_or_id, keep_newer)` | Same, choosing the checkpoint by name or id. |
| `ckpt_undo(v, pre_id)` | Undoes an operation: rolls back to the pre of a pre/post pair (the post stays, so redo = roll back to the post). |
| `ckpt_diff(v, a, b, fn, ctx)` | Lists files **added, removed or modified** between two checkpoints, or between a checkpoint and the live files. Unchanged pages share blocks, so mostly block numbers are compared, and the bytes only when the numbers differ. |
| `ckpt_read(v, name, &tree)` | A read-only tree for reading files inside a checkpoint without rolling back. |
| `ckpt_list(v, out)` | All checkpoints, newest first, with kind, id, generation and pair. |
| `ckpt_find(v, name_or_id)` | Finds a checkpoint by name or id. |
| `ckpt_delete(v, name_or_id)`, `ckpt_delete_kind(v, kind)` | Deletes one checkpoint, or all of one kind; frees only blocks no other tree uses. |

How rollback works: the target root gains a reference, the old live tree is
dropped (freeing only what nothing else uses), and the live root becomes the
target. Up to 16 checkpoints; manual names must be unique, not all digits
(they would look like ids), and not start with `auto-`, `pre-` or `post-`.

### 2.8 Duplication — `features/duplication/duplication.h`

| Function | What it does |
|---|---|
| `dup_copy_page(v, from, to)` | Makes page `to` point at the same data block as page `from` and adds one reference to it. **0 data blocks copied.** |
| `dup_copy_file(v, src, dst)` | A reflink copy of a whole file: creates `dst`'s inode and dentry, shares every page with `dup_copy_page`, and copies the size. |

Writing either copy later always goes to a new block, so that page's shared
block drops from 2 references to 1 and the other file still reads the
original. It works together with checkpoints: a block also kept by a
checkpoint simply has a higher count.

### 2.9 Recovery — `features/recovery/recovery.h`

The superblock (block 1, mirror at block 2) has a magic number, a CRC32
checksum and a list of the **last 4 commits** ("backup roots"), newest
first. Each root records its generation (commit number), live root, the slot
holding its root table and reference counts, and a CRC32 of each of those
two blocks.

| Function | What it does |
|---|---|
| `rec_format(disk)` | Creates an empty filesystem and commits it as generation 1. |
| `rec_commit(v)` | Makes the current state durable, in a crash-safe order: (1) new blocks are already on disk, only in free space; (2) write the root table and counts into the spare slot, which no listed root uses (5 slots for 4 roots, so a crash here damages no backup); (3) flush; (4) write the superblock (new root first, then the 3 previous ones), flush, then the mirror, flush; (5) the allocator records the commit (the oldest root's blocks become reusable). |
| `rec_mount(disk, &v)` | Reads both superblocks, keeps those with a valid checksum, takes the newest, and **rewrites the other copy if it is damaged or older** (otherwise two crashes in a row could break both copies). Then loads the newest root whose tables pass their checksums. Returns primary (0) / mirror (1), or −1 if the disk is not formatted. The live files and **every checkpoint** come back. |
| `rec_mount_ex(disk, &v, back, &info)` | Same, but starts `back` commits before the newest (like btrfs `-o usebackuproot`). If a root's tables are damaged it **falls back** to the next older one. `info` reports which superblock copy and root were used, how many damaged roots were skipped, and how many orphans were cleaned. |
| `rec_read_super(disk, &sb)` | Reads the newest valid superblock (used by the shell's `roots` command). |

What this protects against:

| Problem | What happens |
|---|---|
| Crash at any moment | The last commit's blocks were never reused, so mount finds it complete. Changes after it are lost; nothing is half-applied. |
| Crash while writing the superblock (torn write) | That copy fails its checksum; mount uses the mirror, which holds the previous commit, and repairs the damaged copy. |
| Two crashes in a row, each tearing a different superblock copy | Mount repairs the bad copy after the first crash, so the second can only damage one copy. |
| A file deleted while open, then a crash | The inode was marked orphan in the tree; mount frees it, so no space leaks. |
| A deleted file's blocks reused too early | Not possible: blocks of the last 4 commits are protected, so the committed version of a deleted file survives a crash. |
| The newest commit's tables damaged | Its checksum fails; mount falls back to the previous backup root. |
| Wanting an older state | `rec_mount_ex(..., back = N, ...)` or `btrfs-shell disk.img --backup N` mounts the commit N before the newest. |

**Crash test** (`./build/crash-test -v`): an operation (edit a file, delete
one, add a 3-page file, take and delete checkpoints, delete an open file,
commit) makes 63 disk writes. The test crashes at **every** write, once with
a clean write and once with a torn one (128 crashes), mounts, and checks that
the result is exactly the old state or exactly the new state with every
reference count correct. All 128 pass; a torn superblock write is recovered
through the mirror.

### 2.10 Interactive shell — `tools/btrfs-shell.c`

`./build/btrfs-shell disk.img` mounts (or formats) a file-backed disk.

| Group | Commands |
|---|---|
| Files | `ls`, `write <f> <text>`, `append <f> <text>`, `cat <f>`, `rm <f>`, `mv <old> <new>`, `fill <f> <kb> <char>`, `blocks <f>` (each page's block and reference count) |
| Checkpoints | `checkpoint <name>`, `auto <keep>` / `auto off`, `pre`, `post <pre-id>`, `undo <pre-id>`, `diff <ckpt> [<ckpt>]`, `checkpoints`, `rollback <N>`, `rollback-drop <N>`, `rollback-to <ckpt>`, `ckpt-ls <ckpt>`, `ckpt-cat <ckpt> <f>`, `ckpt-rm <ckpt>`, `ckpt-rm-kind <kind>` |
| Duplication | `cp <src> <dst>` (reflink) |
| Open files | `open <f>` (prints a descriptor), `read <fd>`, `close <fd>` |
| Recovery | `commit`, `crash` (quit without committing), `corrupt-sb` (damage the primary superblock), `roots` (list backup roots), `corrupt-root` (damage the newest commit's tables), `exit` (commit and quit); start with `--backup N` to mount the commit N before the newest |
| Other | `info`, `check` (fsck), `format`, `help` |

### 2.11 Tests, demos and screencast

- **`tests/tests.c`** (14 groups): files and the POSIX API; checkpoints of every kind including retention, pairing, diff, undo/redo, rollback N for every N, a full table, bad names; duplication; crash + remount, torn superblock, file disk across a restart; orphans (read after delete, last close, two descriptors, crash, checkpoints); backup roots (mount 0–3 back, fallback past a damaged root, many commits); two crashes in a row tearing both superblock copies. Every scenario also checks `vol_check() == 0`.
- **`tests/crash_test.c`**: crashes at every one of the 63 writes of an operation, clean and torn (128 crashes); each must recover to exactly the old or the new state.
- **`tests/stress_test.c`**: a randomised model-based test. Random operations (writes, appends, renames, deletes, reflinks, every checkpoint kind, rollback N, undo, diff, deleting open files, commits, crashes, crashes in the middle of a commit with torn writes, mounting older commits) run against the filesystem while a simple in-memory model tracks what every file and checkpoint should contain; after every operation everything is compared. `make test` runs 200 seeds × 400 operations; it has also passed 1,000 × 1,000 (one million operations, 45,465 crashes).
- **`tests/shell_test.sh`**: drives the real shell on a disk file across exits, crashes and restarts (33 checks), including orphans and backup roots.
- **`demo/demo.c`** and **`demo/demo_checkpoints.c`**: narrated demos, all features and one per checkpoint kind.
- **`screencast/`**: the checkpoint recording; `screencast.sh` (checkpoints) and `recovery.sh` (recovery), which replay each demo by themselves.

---

## 3. Functionalities not implemented, and why

This is a teaching model. We kept the parts that show how btrfs works
(copy-on-write, shared blocks, snapshots, crash-safe commits) and left out
parts that would add a lot of code without showing a new idea.

| Not implemented | Why |
|---|---|
| **Real B-trees** with sorted `(objectid, type, offset)` keys, node splitting and merging | A fixed-shape tree (4 children, 4 levels) shows copy-on-write and sharing exactly the same way, and is much shorter and easier to check. Splitting and rebalancing would roughly double the core. |
| **Nested directories** | One flat directory. Directory trees need path lookup and directory inodes; the inode type field (`INODE_DIR`) is there, but there was not enough time to add the rest. |
| **Hard links** (`link()`) | `nlink` is kept and `bfunlink` respects it, but no call creates a second name for the same inode. |
| **Permissions, owners, timestamps** | `mode` is stored but not enforced; there are no users or clocks in the model, so these would not show anything about btrfs. |
| **Chunk tree, multiple devices, RAID** | One device with a fixed layout. Mapping logical addresses to devices is a separate topic from copy-on-write. |
| **Extent tree as B-tree items, back-references** | Reference counts are a plain table saved whole at each commit. Simpler, and enough for 1024 blocks. |
| **Checksums of tree nodes and data blocks (checksum tree), scrub** | Only the superblock and the root/refcount tables are checksummed, so a damaged tree node or data block is not detected. Checksumming every block, and a scrub that checks them all, was out of scope. |
| **Compression, send/receive, quotas** | Separate features of btrfs that do not depend on the parts we studied. |
| **Log tree / fast `fsync`** | Only full commits; logging is an optimisation on top of commits. |
| **Writable snapshots (subvolumes)** | Checkpoints are read-only; you change one by rolling back to it and writing to the live tree. |
| **Deduplication by scanning contents** | Duplication shares blocks when you ask for a copy (reflink); it does not search for identical data already on disk. |
| **Handling a full disk** | When the disk is full the program stops with a message instead of returning an error such as `ENOSPC`. |
| **Concurrency, mounting through FUSE** | Single-threaded, used through our shell. Locking and the FUSE interface would be large additions unrelated to the features. |
| **Larger sizes** | Limits are 4 MiB disk, 15 files, 64 KiB per file, 16 checkpoints, chosen so that tables fit in one block and the code stays simple. |

Known limitation: open file descriptors are not closed when you roll back, so
an open descriptor may refer to a file that no longer exists in the restored
version.

---

## 4. Help received from outside the group

| Source | What it helped with |
|---|---|
| **Claude Code (Anthropic's AI coding assistant)** | Used throughout the project. It wrote much of the code in its current form (the simplified core, the checkpoint kinds, duplication, recovery), fixed compile errors and integrated our file layer, and wrote the tests, demo programs, screencast script and much of this documentation. The team decided the design and features (based on our presentation), directed the work, reviewed and tested the results, and recorded the demo. |
| **Online references** | [btrfs documentation](https://btrfs.readthedocs.io/) (on-disk format, trees, snapshots); O. Rodeh, J. Bacik, C. Mason, *"BTRFS: The Linux B-Tree Filesystem"*, ACM Transactions on Storage, 2013 (copy-on-write and reference counting); [snapper documentation](http://snapper.io/) (manual / timeline / pre-post snapshot kinds). |

---

## 5. Contribution of each group member

The work was shared equally.

| Member | Contribution | What they did |
|---|---|---|
| **Christy George Joseph** | 33.3 % | **Core (initial / basic implementation):** the first versions of the disk, allocator, copy-on-write tree and volume, including the inode list. **Checkpointing:** manual, auto, pre/post checkpoints, rollback N back, undo, diff. |
| **Pruthu Gambhir** | 33.3 % | **Core (final / advanced implementation):** the POSIX-style file layer (`filesystem.c`: inodes, dentries, file descriptors, `bfopen`/`bfread`/`bfwrite`/`bflseek`/`bfrename`/`bfunlink`) and documenting the core code. **Recovery:** superblock and mirror, crash-safe commit, mount. |
| **Arnav Sharma** | 33.3 % | **Duplication:** reflink copies of pages and files. **Core:** work on the shared core modules. |
