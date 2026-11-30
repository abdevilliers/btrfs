#include "recovery.h"
#include "filesystem.h"
#include <string.h>

typedef struct {
    uint32_t  next_id, pad;
    RootEntry entry[MAX_CKPT];
} TableBlock;

_Static_assert(sizeof(TableBlock) <= BLOCK_SIZE, "root table must fit a block");
_Static_assert(NBLOCKS * sizeof(uint32_t) <= BLOCK_SIZE, "refcounts must fit a block");
_Static_assert(sizeof(Superblock) <= BLOCK_SIZE, "superblock must fit a block");
_Static_assert(NROOTS == ALLOC_HISTORY, "one protected commit per backup root");
_Static_assert(NSLOTS == NROOTS + 1, "a spare slot for the commit being written");

uint32_t crc32(const void *data, uint32_t len)
{
    const uint8_t *p = data;
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static uint32_t sb_csum(const Superblock *sb)
{
    Superblock tmp;
    memcpy(&tmp, sb, sizeof tmp);
    tmp.csum = 0;
    return crc32(&tmp, sizeof tmp);
}

static int sb_load(Disk *d, uint32_t blk, Superblock *sb)
{
    uint8_t buf[BLOCK_SIZE];
    disk_read(d, blk, buf);
    memcpy(sb, buf, sizeof *sb);
    if (sb->magic != SB_MAGIC || sb->csum != sb_csum(sb)) return 0;
    if (sb->nroots < 1 || sb->nroots > NROOTS) return 0;
    for (uint32_t i = 0; i < sb->nroots; i++)
        if (sb->roots[i].slot >= NSLOTS) return 0;
    return 1;
}

/* newest valid superblock: 0 primary, 1 mirror, -1 none */
static int sb_newest(Disk *d, Superblock *out)
{
    Superblock a, b;
    int va = sb_load(d, SB_PRIMARY, &a), vb = sb_load(d, SB_MIRROR, &b);
    if (va && (!vb || a.roots[0].generation >= b.roots[0].generation)) { *out = a; return 0; }
    if (vb) { *out = b; return 1; }
    return -1;
}

int rec_read_super(Disk *d, Superblock *sb) { return sb_newest(d, sb); }

Volume *rec_format(Disk *d)
{
    uint8_t zero[BLOCK_SIZE] = {0};
    disk_write(d, SB_PRIMARY, zero);
    disk_write(d, SB_MIRROR, zero);
    Volume *v = vol_create(d);
    rec_commit(v);
    return v;
}

int rec_commit(Volume *v)
{
    Superblock old;
    int have = sb_newest(v->disk, &old) >= 0;
    uint32_t keep = have ? (old.nroots < NROOTS ? old.nroots : NROOTS - 1) : 0;

    /* the slot that NO listed root uses (not even the one being dropped:
     * until the new superblock is written, it is still a valid backup) */
    uint32_t slot = 0, used = 0;
    uint64_t gen = v->generation;
    for (uint32_t i = 0; have && i < old.nroots; i++) used |= 1u << old.roots[i].slot;
    for (uint32_t i = 0; have && i < old.nroots; i++)
        if (old.roots[i].generation > gen) gen = old.roots[i].generation;
    while (used & (1u << slot)) slot++;
    gen++;

    /* 2. root table + refcounts into that slot */
    uint8_t tbuf[BLOCK_SIZE] = {0}, rbuf[BLOCK_SIZE] = {0};
    TableBlock *tb = (TableBlock *)tbuf;
    tb->next_id = v->next_id;
    memcpy(tb->entry, v->table, sizeof v->table);
    memcpy(rbuf, alloc_table(v->alloc), NBLOCKS * sizeof(uint32_t));
    disk_write(v->disk, SLOT_BASE + 2 * slot, tbuf);
    disk_write(v->disk, SLOT_BASE + 2 * slot + 1, rbuf);

    disk_flush(v->disk);                             /* 3. flush */

    /* 4. superblock: new root first, then the previous ones */
    Superblock sb;
    memset(&sb, 0, sizeof sb);
    sb.magic = SB_MAGIC;
    sb.nblocks = NBLOCKS;
    sb.block_size = BLOCK_SIZE;
    sb.roots[0] = (RootBackup){ gen, v->live.root, slot,
                                crc32(tbuf, BLOCK_SIZE), crc32(rbuf, BLOCK_SIZE) };
    for (uint32_t i = 0; i < keep; i++) sb.roots[i + 1] = old.roots[i];
    sb.nroots = keep + 1;
    sb.csum = sb_csum(&sb);

    uint8_t buf[BLOCK_SIZE] = {0};
    memcpy(buf, &sb, sizeof sb);
    disk_write(v->disk, SB_PRIMARY, buf);
    disk_flush(v->disk);
    disk_write(v->disk, SB_MIRROR, buf);
    disk_flush(v->disk);

    alloc_commit(v->alloc);                          /* 5. */
    v->generation = gen;
    v->sb_slot = slot;
    return 0;
}

/* Read a root's two tables and check their checksums. */
static int load_root(Disk *d, const RootBackup *r, uint8_t *tbuf, uint8_t *rbuf)
{
    disk_read(d, SLOT_BASE + 2 * r->slot, tbuf);
    disk_read(d, SLOT_BASE + 2 * r->slot + 1, rbuf);
    return crc32(tbuf, BLOCK_SIZE) == r->table_csum && crc32(rbuf, BLOCK_SIZE) == r->refs_csum
        && r->live_root < NBLOCKS;
}

int rec_mount_ex(Disk *d, Volume **out, int back, MountInfo *info)
{
    Superblock sb;
    int copy = sb_newest(d, &sb);                    /* 1-2. newest valid sb */
    if (copy < 0 || back < 0 || (uint32_t)back >= sb.nroots) return -1;

    /* repair the other superblock copy if it is damaged or older, so a
     * second crash during the next commit cannot take out both copies */
    Superblock other;
    uint32_t other_blk = copy == 0 ? SB_MIRROR : SB_PRIMARY;
    int repaired = 0;
    if (!sb_load(d, other_blk, &other) || memcmp(&other, &sb, sizeof sb) != 0) {
        uint8_t buf[BLOCK_SIZE] = {0};
        memcpy(buf, &sb, sizeof sb);
        disk_write(d, other_blk, buf);
        disk_flush(d);
        repaired = 1;
    }

    uint8_t tbuf[BLOCK_SIZE], rbuf[BLOCK_SIZE];
    uint32_t r = (uint32_t)back;                     /* 3. first usable root */
    while (r < sb.nroots && !load_root(d, &sb.roots[r], tbuf, rbuf)) r++;
    if (r == sb.nroots) return -1;

    Volume *v = vol_create(d);
    TableBlock *tb = (TableBlock *)tbuf;
    v->next_id = tb->next_id;
    memcpy(v->table, tb->entry, sizeof v->table);
    alloc_load(v->alloc, (const uint32_t *)rbuf);

    /* protect the blocks of every listed root, in the superblock's order,
     * so the allocator drops the same root the next commit drops from the
     * list (a damaged root keeps its place, unprotected) */
    for (uint32_t i = 0; i < sb.nroots; i++) {
        uint8_t t2[BLOCK_SIZE], r2[BLOCK_SIZE];
        int ok = load_root(d, &sb.roots[i], t2, r2);
        alloc_protect(v->alloc, ok ? (const uint32_t *)r2 : NULL);
    }

    v->live.root = sb.roots[r].live_root;            /* 4. resume */
    v->generation = sb.roots[r].generation;
    v->sb_slot = sb.roots[r].slot;

    int orphans = fs_orphan_cleanup(v);              /* 5. orphan cleanup */

    if (info) {
        info->sb_copy = copy;
        info->root_used = (int)r;
        info->roots_skipped = (int)r - back;
        info->orphans_cleaned = orphans;
        info->sb_repaired = repaired;
        info->generation = v->generation;
    }
    *out = v;
    return copy;
}

int rec_mount(Disk *d, Volume **out) { return rec_mount_ex(d, out, 0, NULL); }
