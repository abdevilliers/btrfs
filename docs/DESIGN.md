# toy-btrfs — design

## 1. Abstract disk (`core/disk.h`)

```c
typedef struct DiskOps {
    void (*read)(Disk *, uint32_t blk, void *buf);
    void (*write)(Disk *, uint32_t blk, const void *buf);
    void (*flush)(Disk *);
    void (*destroy)(Disk *);
} DiskOps;
struct Disk { const DiskOps *ops; uint32_t nblocks; unsigned long reads, writes; };
```

A concrete disk embeds `Disk` as its first member (C "inheritance") and
supplies the four functions. Two exist: `ramdisk_create()` (tests, demo;
keeps its contents after the Volume is dropped, which is how a crash is
simulated) and `filedisk_open()` (the shell; survives a real restart).

## 2. Allocator (`core/allocator.h`)

Two arrays of `uint32_t`, one entry per block:

| array | meaning |
|---|---|
| `refs[b]` | number of parents (tree slots or root entries) pointing at `b` now |
| `committed[b]` | `refs[b]` at the last commit |

`alloc_block` returns the first block with `refs == 0 && committed == 0`.
The second condition is the whole of crash safety: a block that the last
committed tree uses is never overwritten before the next commit.

## 3. Copy-on-write tree (`core/cowtree.h`)

```c
typedef struct { uint32_t child[4]; } Node;   /* one node per block, 0 = empty */
```

Four levels of nodes; level-1 nodes point at data blocks. Page `p` uses
child index `(p >> 2*(level-1)) & 3` at each level, giving 256 pages.

### node_cow — copy or not

| situation | action |
|---|---|
| block is new (0) | allocate an empty node |
| `refs == 1` and not committed | modify in place |
| `refs > 1` (shared with a checkpoint/other tree) | copy; every child +1; old node −1 |
| `refs == 1` but committed | same copy; old node drops to 0 so its children go −1 again: net "refs move" to the copy |

`cowtree_set` walks top-down (root first), applying `node_cow` at each
level, so by the time a child is examined its count already includes every
tree that can reach it. The old data block of the page is dropped.

`cowtree_drop(blk, level)` decrements a block; only if it reaches 0 does it
recurse into its children. Dropping a tree therefore stops at the first
shared block and frees exactly what only that tree used.

## 4. Volume (`core/volume.h`)

```c
typedef struct {
    uint32_t used, id, root;
    uint32_t kind;                   /* manual / auto / pre / post */
    uint64_t generation;
    uint32_t pair, pad;              /* pre <-> post partner id */
    char     name[32];
} RootEntry;                         /* one checkpoint */

typedef struct {
    Disk *disk; Allocator *alloc;
    CowTree  live;                   /* writable tree */
    RootEntry table[16];             /* root table */
    uint32_t next_id; uint64_t generation; uint32_t sb_slot;
} Volume;
```

`vol_write_page` always allocates a fresh data block, writes it, then
`cowtree_set`s the page. `vol_check` walks the live tree and all checkpoint
trees, counting each pointer once per *distinct* parent node, and compares
with `refs[]`.

## 5. Inodes and files (`core/filesystem.h`, `core/fs.h`)

```c
typedef struct { uint32_t ino, type, size, nlink, mode; } Inode;   /* type: free/file/dir */
typedef struct { uint32_t used, inode_slot; char name[24]; } Dentry;
```

Layout of every tree: page 0 is the inode table (15 inodes), page 1 the
dentry table (32 names → inode slot, one flat directory), and the file in
inode slot `i` stores page `k` at tree page `2 + 16*i + k`. Inode numbers
start at 257 as in btrfs. Names live in dentries, not inodes, so a rename
only rewrites the dentry page.

`filesystem.h` is a POSIX-style API on the live tree, with a global file
descriptor table and a `FileOps` method table:

| call | behaviour |
|---|---|
| `bfopen(v, name, flags)` | `BF_O_RDONLY/WRONLY/RDWR`, `BF_O_CREAT`, `BF_O_TRUNC`, `BF_O_APPEND` |
| `bfread / bfwrite(fd, buf, n)` | at the fd's offset, page by page; a page whose bytes do not change is not rewritten, so it stays shared with checkpoints |
| `bflseek(fd, off, whence)` | `BF_SEEK_SET/CUR/END` |
| `bfrename(v, old, new)` | replaces `new` if it exists |
| `bfunlink(v, name)` | drops the dentry; frees data when `nlink` reaches 0 |

`fs.h` adds whole-file helpers that take a `CowTree`, so the same code
reads the live filesystem or any checkpoint: `fs_lookup`, `fs_list`,
`fs_read`, plus `fs_write` (replace a whole file, skipping unchanged pages)
used by the shell, demo and duplication.

Read path: superblock → live root → page 1 (dentry) → page 0 (inode) →
data pages → blocks (mirrors btrfs: superblock → root tree → FS tree →
DIR_ITEM → INODE_ITEM → EXTENT_DATA → disk).

## 6. Checkpointing (`features/checkpoint`)

### One primitive

Every kind of checkpoint is made by the same internal `take()`:

```
take(kind, name, pair):
    entry = free root-table slot
    entry.root = live.root;  refs[live.root]++      # 0 blocks copied
    entry.id = next_id++;    entry.generation = last commit
```

### Kinds

| kind | API | purpose | lifetime |
|---|---|---|---|
| MANUAL | `ckpt_create(v, name)` | a user-chosen point ("before-refactor") | until deleted |
| AUTO | `ckpt_auto(v, keep)` | periodic safety net; the shell takes one on every commit after `auto <keep>` | retention: before taking a new one, the oldest AUTO ones are dropped so at most `keep` remain (also when the table is full) |
| PRE | `ckpt_pre(v)` → id | state just before a risky operation | until deleted |
| POST | `ckpt_post(v, pre_id)` → id | state just after it; `pair` links PRE ↔ POST | until deleted (deleting one unlinks the other) |

Manual names must be unique, must not be all digits (they would look like
ids) and must not start with `auto-`, `pre-` or `post-` (generated names).
Anywhere a checkpoint is named, its id works too.

### Operations

| operation | steps | cost |
|---|---|---|
| write after a checkpoint | `node_cow` sees `refs > 1` on the path and copies it; old data block −1 (the checkpoint keeps it) | only the changed path |
| `ckpt_rollback(ckpt, keep_newer)` | `refs[target]++`, drop old live tree, `live.root = target`; with `keep_newer = 0` delete checkpoints with a larger id | frees only blocks the old live tree alone used |
| `ckpt_rollback_back(n, keep_newer)` | sort all checkpoints by id, newest first; roll back to element `n-1` | — |
| `ckpt_undo(pre_id)` | roll back to a PRE checkpoint, keeping newer ones | — |
| `ckpt_diff(a, b)` | list both trees' files; per file compare size, then each page's block number, and only if the numbers differ the bytes | mostly pointer compares |
| `ckpt_delete(ckpt)` / `ckpt_delete_kind(kind)` | drop the tree(s), clear entries | frees only private blocks |
| `ckpt_read(ckpt)` | a read-only `CowTree` for `fs_read` / `fs_list` | — |

**Rolling back N checkpoints.** Because every checkpoint is an independent
root (not a diff against the previous one), rolling back to "3 back" is the
same cost as "1 back", whatever the kinds in between, and checkpoints newer
than the target remain usable (roll forward), unless `keep_newer = 0`.

Example (from `make demo`):

```
PRE checkpoint 9, then a risky operation:
POST checkpoint 10. what the operation changed:
  - removed  todo.txt
  ~ modified notes.txt
  + added    tmp.log
1 back: id 10 post   post-10
2 back: id 9  pre    pre-9
3 back: id 8  auto   auto-8
4 back: id 7  auto   auto-7      <- auto 5 and 6 removed by retention (keep 2)
```

## 7. Duplication (`features/duplication`)

```
dup_copy_page(v, from, to):
    blk = cowtree_get(live, from)
    alloc_ref(blk)                 # "to" will hold a reference
    cowtree_set(live, to, blk)     # copies shared path, drops to's old block
```

`dup_copy_file(src, dst)` creates `dst`'s inode, calls `dup_copy_page` for
each page and sets the size. 0 data blocks copied. Writing either file later
uses a fresh block (data is never written in place), so the shared block's
count drops 2 → 1 and the other file still reads the original. Works with
checkpoints automatically: a block a checkpoint also shares simply has a
higher count.

## 8. Recovery (`features/recovery`)

```c
typedef struct {
    uint64_t generation;           /* commit number */
    uint32_t live_root, slot;      /* slot: where its root table + refcounts are */
    uint32_t table_csum, refs_csum;/* CRC32 of those two blocks */
} RootBackup;

typedef struct {
    uint32_t magic, csum;          /* "BTRF", CRC32 of this struct */
    uint32_t nblocks, block_size, nroots, pad;
    RootBackup roots[4];           /* the last 4 commits, newest first */
} Superblock;                      /* at block 1, mirror at block 2 */
```

Five table slots (blocks 3–12): one per backup root plus a spare, so a
commit always writes its tables into a slot no listed root uses. The
allocator keeps the reference tables of the last 4 commits **in the same
order as the superblock's list** and treats a block as in use if any of them
uses it, so every listed root stays mountable. (Both details were found by
the randomised stress test: with 4 slots a crash mid-commit could damage the
oldest listed root, and with the history in a different order than the list,
a backup mount followed by commits left a listed root unprotected.)

**rec_commit**
1. New nodes/data are already on disk, only in blocks no recent commit uses.
2. Pick the slot that no listed root uses; write the root table and refcount table there.
3. Flush.
4. Superblock = new root + the 3 previous roots; write it, flush, write the mirror, flush.
5. The allocator records the commit and forgets the oldest one.

**rec_mount / rec_mount_ex(back)**
1. Read both superblocks; keep those with correct magic and checksum; take the newest. If the other copy is damaged or older, rewrite it now, so two crashes in a row cannot break both copies.
2. Starting at root `back`, take the first root whose two tables match their checksums (fallback past damaged roots).
3. Load its root table and refcounts; protect the blocks of every listed root, in list order (a damaged root keeps its place, unprotected).
4. `live.root = root.live_root` — the live tree and every checkpoint are back.
5. Orphan cleanup: free every inode marked orphan (no descriptor survives a crash).

**Orphans.** `bfunlink` of a file that a descriptor still has open marks its
inode `INODE_ORPHAN` instead of freeing it; reads and writes through the
descriptor keep working; the last `bfclose` frees it. Because the mark is in
the inode table (a page of the tree), it is committed like everything else,
and `fs_orphan_cleanup` at mount frees orphans left by a crash. Rolling back
to a checkpoint that holds an orphan also cleans it. Freeing a volume
(`vol_free`, i.e. unmount or crash) closes its descriptors through the
`vol_on_free` hook.

**Why a crash is safe at every point**

| crash during | result at mount |
|---|---|
| normal operation (before step 2) | old superblock → old root → old tree, untouched because its blocks are protected |
| step 2–3 | the slot being written belongs to no root that is kept; nothing points at it |
| step 4, primary torn | primary fails CRC, mirror (previous commit) used |
| step 4, between primary and mirror | primary has the higher generation, used |

**Crash-injection test** (`tests/crash_test.c`). `faultdisk_create` wraps a
RAM disk; `faultdisk_arm(d, k, torn)` makes write `k` the last one to reach
the disk (torn: only its first 64 bytes). After the crash the program keeps
running on a private copy, so the frozen disk is exactly what a power cut
would leave. The test runs an operation of 63 writes, crashes at each write
clean and torn (128 runs), mounts, and requires exactly the old or the new
state with `vol_check() == 0`. Result: 124 old, 4 new, 0 broken; the torn
superblock case mounts from the mirror.

# Filesystem & Duplication Reference

## Structs (`filesystem.h`)

* **`Inode`**: Stores file metadata on Page `0` (`ino`, `type`, `size`, `nlink`, `mode`).
* **`Dentry`**: Mapping file name `name[24]` to an `Inode`. 
* **`InodeTable`**: Fixed-size table of `MAXFILES` (`15`) `Inode` entries stored on Page `0`.
* **`DentryTable`**: Fixed-size table of `MAXDENTRIES` (`32`) `Dentry` entries stored on Page `1`.
* **`FsFile`**: Represents an open file descriptor slot in memory, tracking `used`, `vol`, `inode_slot`, byte `offset`, access `flags`, and a `fops` vtable pointer.
* **`FdTable`**: In-memory table of `MAXOPENFILES` (`32`) `FsFile` slots (`g_fdt`).
* **`FileOps`**: Function-pointer ops table for the eight POSIX file operations (`open`, `creat`, `read`, `write`, `lseek`, `rename`, `unlink`, `close`).

---

## Functions

### POSIX File Operations (`filesystem.h`)

* **`bfopen(Volume *v, const char *name, int flags)`**: Opens an existing file(or creates), handles `BF_O_TRUNC` and `BF_O_APPEND`, and returns an open file descriptor (`fd`).
* **`bfcreat(Volume *v, const char *name, uint32_t mode)`**: Creates or truncates a file for writing (`bfopen` with `BF_O_WRONLY | BF_O_CREAT | BF_O_TRUNC`).
* **`bfread(int fd, void *buf, size_t count)`**: Reads up to `count` bytes from `fd` starting at its current `offset` across 4 KiB pages, advancing `offset`.
* **`bfwrite(int fd, const void *buf, size_t count)`**: Performs chunked read-modify-write across 4 KiB pages via CoW, updates `offset`, and grows `Inode.size` if written past EOF.
* **`bflseek(int fd, int32_t offset, int whence)`**: Moves `fd`'s byte cursor relative to start (`BF_SEEK_SET`), current position (`BF_SEEK_CUR`), or EOF (`BF_SEEK_END`).
* **`bfrename(Volume *v, const char *oldname, const char *newname)`**: Updates a file's `Dentry` name on Page `1` (overwriting `newname` if it exists) while leaving its `Inode` and data blocks unchanged.
* **`bfunlink(Volume *v, const char *name)`**: Clears the file's `Dentry`, decrements `nlink`, and frees its `CowTree` data pages when `nlink` reaches `0`.
* **`bfclose(int fd)`**: Releases the `FsFile` slot in the descriptor table.

### Layout Helpers (`filesystem.h`)

* **`fs_file_page(uint32_t inode_slot, uint32_t k)`**: Computes the `CowTree` logical page number.
* **`fs_load_inodes(const CowTree *t, InodeTable *it)`**: Reads Page `0` from `t` and unpacks it into `it`.
* **`fs_load_dentries(const CowTree *t, DentryTable *dt)`**: Reads Page `1` from `t` and unpacks it into `dt`.

### Reflink Duplication (`duplication.h`)

* **`dup_copy_page(Volume *v, uint32_t from, uint32_t to)`**: Duplicates page `from` into `to`.
* **`dup_copy_file(Volume *v, const char *src, const char *dst)`**: Creates a destination inode/dentry for `dst`, copies its byte size from `src`, and reflinks all `16` data pages via `dup_copy_page` with zero data block copies.
