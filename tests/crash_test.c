/* crash_test.c - crash at EVERY disk write of an operation and check that
 * mount always gives exactly the old state or exactly the new one.
 *
 *   ./build/crash-test        summary
 *   ./build/crash-test -v     one line per crash point (for demos)
 *
 * The operation changes a file, deletes one, adds a 3-page file, takes a
 * checkpoint, deletes another checkpoint, deletes an OPEN file (orphan),
 * and commits. Each run uses a fault disk that loses power at write k
 * (k = 0 .. all writes), once with clean writes and once with the fatal
 * write torn in half. */
#include <stdio.h>
#include <string.h>
#include "fs.h"
#include "checkpoint.h"
#include "recovery.h"

static int verbose;

static int file_is(const CowTree *t, const char *name, const char *want)
{
    static char buf[MAX_FILE_SIZE + 1];
    long n = fs_read(t, name, buf, MAX_FILE_SIZE);
    if (n < 0) return want == NULL;
    buf[n] = 0;
    return want && strcmp(buf, want) == 0;
}

static char big[3 * BLOCK_SIZE];

/* old state: committed before the crash window */
static Volume *setup(Disk *fd)
{
    Volume *v = rec_format(fd);
    fs_write(v, "a.txt", "old a", 5);
    fs_write(v, "b.txt", "old b", 5);
    fs_write(v, "tmp.log", "scratch", 7);
    ckpt_create(v, "c1");
    rec_commit(v);
    return v;
}

/* the operation that gets interrupted */
static void operation(Volume *v)
{
    fs_write(v, "a.txt", "NEW a", 5);
    fs_delete(v, "b.txt");
    fs_write(v, "c.bin", big, sizeof big);
    ckpt_create(v, "c2");
    ckpt_delete(v, "c1");
    int fd = bfopen(v, "tmp.log", BF_O_RDONLY);     /* deleted while open */
    bfunlink(v, "tmp.log");
    (void)fd;
    rec_commit(v);
}

static int is_old(Volume *v)
{
    CowTree t;
    return file_is(&v->live, "a.txt", "old a") && file_is(&v->live, "b.txt", "old b")
        && file_is(&v->live, "tmp.log", "scratch") && file_is(&v->live, "c.bin", NULL)
        && ckpt_read(v, "c1", &t) == 0 && file_is(&t, "a.txt", "old a")
        && ckpt_find(v, "c2") == NULL;
}

static int is_new(Volume *v)
{
    CowTree t;
    static char got[sizeof big];
    return file_is(&v->live, "a.txt", "NEW a") && file_is(&v->live, "b.txt", NULL)
        && file_is(&v->live, "tmp.log", NULL)
        && fs_read(&v->live, "c.bin", got, sizeof got) == (long)sizeof big && !memcmp(got, big, sizeof big)
        && ckpt_find(v, "c1") == NULL && ckpt_read(v, "c2", &t) == 0
        && fs_orphan_count(&v->live) == 0;
}

/* What was the fatal write? Name it from the block number. */
static const char *what(uint32_t blk)
{
    if (blk == SB_PRIMARY) return "superblock";
    if (blk == SB_MIRROR) return "superblock mirror";
    if (blk >= SLOT_BASE && blk < FIRST_FREE) return (blk - SLOT_BASE) % 2 ? "refcount table" : "root table";
    return "tree / data block";
}

/* record which block each write goes to, by running once without a crash */
static uint32_t trace[4096];
static long ntrace;
static int tracing;
typedef struct { Disk base; Disk *inner; } TraceDisk;
static void tr_read(Disk *d, uint32_t b, void *buf) { disk_read(((TraceDisk *)d)->inner, b, buf); }
static void tr_write(Disk *d, uint32_t b, const void *buf) { if (tracing && ntrace < 4096) trace[ntrace++] = b; disk_write(((TraceDisk *)d)->inner, b, buf); }
static void tr_flush(Disk *d) { disk_flush(((TraceDisk *)d)->inner); }
static void tr_destroy(Disk *d) { (void)d; }
static const DiskOps tr_ops = { tr_read, tr_write, tr_flush, tr_destroy };

int main(int argc, char **argv)
{
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    for (unsigned i = 0; i < sizeof big; i++) big[i] = (char)('A' + i % 26);

    /* 1. how many writes does the operation make, and to which blocks? */
    Disk *inner = ramdisk_create();
    TraceDisk td = { { &tr_ops, NBLOCKS, 0, 0 }, inner };
    Volume *v = setup(&td.base);           /* setup's writes are not traced */
    tracing = 1;
    operation(v);
    tracing = 0;
    long total = ntrace;
    vol_free(v);
    disk_destroy(inner);
    printf("crash test: the operation makes %ld disk writes; crashing at each one\n", total);
    printf("            (2 x %ld = %ld crashes: clean and torn)\n\n", total + 1, 2 * (total + 1));

    int bad = 0, olds = 0, news = 0, fell_back = 0;
    for (int torn = 0; torn <= 1; torn++) {
        if (verbose) printf("%s writes:\n", torn ? "TORN (only the first 64 bytes of the fatal write land)" : "CLEAN");
        for (long k = 0; k <= total; k++) {
            inner = ramdisk_create();
            Disk *fd = faultdisk_create(inner);
            v = setup(fd);
            faultdisk_arm(fd, k, torn);
            operation(v);
            vol_free(v);                      /* the crash */
            disk_destroy(fd);

            MountInfo mi;
            int r = rec_mount_ex(inner, &v, 0, &mi);
            const char *res;
            if (r < 0) { res = "MOUNT FAILED"; bad++; }
            else {
                int check = vol_check(v), o = is_old(v), n = is_new(v);
                if (check || (!o && !n)) { res = "BROKEN"; bad++; }
                else if (o) { res = "old state"; olds++; }
                else { res = "new state"; news++; }
                if (r == 1) fell_back++;
                if (verbose)
                    printf("  crash at write %2ld (%-17s) -> mounted gen %llu from %-7s : %-9s check %s%s\n",
                           k, k < total ? what(trace[k]) : "none: completed",
                           (unsigned long long)mi.generation, r ? "mirror" : "primary", res,
                           check ? "FAILED" : "OK",
                           mi.orphans_cleaned ? ", orphan cleaned" : "");
                vol_free(v);
            }
            if (!verbose && (r < 0 || (strcmp(res, "old state") && strcmp(res, "new state"))))
                printf("  crash at write %ld (%s, %s): %s\n", k, k < total ? what(trace[k]) : "none",
                       torn ? "torn" : "clean", res);
            disk_destroy(inner);
        }
        if (verbose) putchar('\n');
    }
    printf("results: %d old state, %d new state, %d broken; %d mounts used the mirror superblock\n",
           olds, news, bad, fell_back);
    if (bad) { puts("crash test FAILED"); return 1; }
    puts("crash test passed: every crash point recovers to exactly the old or the new state");
    return 0;
}
