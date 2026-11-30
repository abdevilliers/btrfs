/* recovery.h - survive crashes by never overwriting recent commits
 * (btrfs counterpart: transaction commit, superblock + mirror, backup
 *  roots, orphan cleanup at mount).
 *
 * Superblock (block 1, mirror at block 2) lists the last NROOTS (4) commits,
 * newest first: the "backup roots". Each one names its live root and the
 * slot holding its root table + refcount table, with a checksum of each.
 * The allocator never reuses a block that any listed commit uses.
 *
 * rec_commit writes, in a safe order:
 *   1. (new tree/data blocks are already on disk, in free space only)
 *   2. root table + refcount table into the slot no listed root uses
 *      (5 slots for 4 roots, so a crash here damages no listed root)
 *   3. flush
 *   4. superblock (new root first, then the 3 previous), flush, mirror, flush
 *   5. the allocator records the commit (blocks of the oldest dropped root
 *      become reusable)
 * A crash at any point leaves either the old or the new commit intact.
 *
 * rec_mount reads both superblocks, keeps those with a valid checksum,
 * takes the newest, and loads the newest root whose tables pass their
 * checksums - falling back to older roots if they do not. It rewrites the
 * other superblock copy if that one is damaged or older (so two crashes in
 * a row cannot break both), then frees orphan files (deleted while open,
 * then the system crashed).
 */
#ifndef RECOVERY_H
#define RECOVERY_H

#include "volume.h"

#define SB_MAGIC 0x42545246u   /* "BTRF" */

typedef struct {
    uint64_t generation;       /* commit number */
    uint32_t live_root;
    uint32_t slot;             /* where its root table + refcounts are */
    uint32_t table_csum;       /* CRC32 of the root-table block */
    uint32_t refs_csum;        /* CRC32 of the refcount block */
} RootBackup;                  /* 24 bytes, no padding */

typedef struct {
    uint32_t magic, csum;      /* csum: CRC32 of this struct with csum = 0 */
    uint32_t nblocks, block_size;
    uint32_t nroots, pad;
    RootBackup roots[NROOTS];  /* roots[0] = newest commit */
} Superblock;

typedef struct {
    int sb_copy;               /* 0 = primary superblock, 1 = mirror */
    int root_used;             /* 0 = newest commit, n = n commits older */
    int roots_skipped;         /* newer roots that failed their checksums */
    int orphans_cleaned;       /* orphan files freed during mount */
    int sb_repaired;           /* the other superblock copy was rewritten */
    uint64_t generation;
} MountInfo;

Volume *rec_format(Disk *d);              /* empty fs, committed as gen 1 */
int     rec_commit(Volume *v);

/* Mount the newest usable commit. Returns 0 if the primary superblock was
 * used, 1 for the mirror, -1 if nothing valid (not formatted). */
int     rec_mount(Disk *d, Volume **out);

/* Mount, starting `back` commits before the newest (0 = newest; like btrfs
 * `-o usebackuproot`). Falls back further if a root is damaged. Fills info
 * (may be NULL). Returns as rec_mount. */
int     rec_mount_ex(Disk *d, Volume **out, int back, MountInfo *info);

/* Read the newest valid superblock (for listing roots). -1 if none. */
int     rec_read_super(Disk *d, Superblock *sb);

uint32_t crc32(const void *data, uint32_t len);

#endif
