/* stress_test.c - randomised model-based test of checkpointing + recovery.
 *
 *   ./build/stress-test [seeds] [ops]      default 200 seeds x 400 ops
 *
 * Random operations run against the real filesystem while a simple
 * in-memory model tracks what every file and checkpoint SHOULD contain.
 * After every operation the two are compared: live files, every
 * checkpoint's files, kinds, ids, pre/post pairs, diff results, orphan
 * counts, and vol_check(). Crashes (also in the middle of a commit, with
 * torn writes) and mounting older commits move the model to the matching
 * committed state. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fs.h"
#include "checkpoint.h"
#include "duplication.h"
#include "recovery.h"

#define NF     8                 /* file names used */
#define FMAX   (2 * BLOCK_SIZE)  /* max file size used (keeps the disk from filling) */
#define NFD    3                 /* orphan descriptors held at once */

static const char *fname[NF] = { "a", "b", "c", "d", "e", "f", "g", "h" };

typedef struct { int exists[NF]; uint32_t len[NF]; char data[NF][FMAX]; } FileSet;
typedef struct { int used; uint32_t id, kind, pair; char name[CKPT_NAME]; FileSet fs; } MCkpt;
typedef struct { FileSet live; MCkpt ck[MAX_CKPT]; uint32_t next_id; } State;

static State *M;                  /* model of the live (uncommitted) state */
static State *roots[NROOTS];      /* model of the committed backup roots, newest first */
static int nroots;

static Disk *inner, *disk;        /* disk = fault disk wrapping a RAM disk */
static Volume *v;
static unsigned long rng;
static long op_no;
static int seed_no, failures;
static const char *op_name;

static int fds[NFD], fd_slot[NFD];   /* open orphan descriptors */
static FileSet fd_content;           /* content each orphan had when unlinked */
static int nfd;

static uint32_t rnd(uint32_t n) { rng = rng * 6364136223846793005UL + 1442695040888963407UL; return (uint32_t)(rng >> 33) % n; }

#define FAIL(...) do { printf("  seed %d op %ld (%s): ", seed_no, op_no, op_name); printf(__VA_ARGS__); putchar('\n'); failures++; return 0; } while (0)

/* ---------------- comparing the real fs with the model ---------------- */

static int tree_matches(const CowTree *t, const FileSet *want, const char *what)
{
    FsEntry l[MAXDENTRIES];
    int n = fs_list(t, l), expect = 0;
    for (int i = 0; i < NF; i++) expect += want->exists[i];
    if (n != expect) FAIL("%s: %d files, expected %d", what, n, expect);
    static char buf[MAX_FILE_SIZE];
    for (int i = 0; i < NF; i++) {
        if (!want->exists[i]) continue;
        long r = fs_read(t, fname[i], buf, MAX_FILE_SIZE);
        if (r != (long)want->len[i] || memcmp(buf, want->data[i], want->len[i]))
            FAIL("%s: file %s wrong (len %ld, expected %u)", what, fname[i], r, want->len[i]);
    }
    return 1;
}

static int sort_ids(const State *s, int idx[MAX_CKPT])   /* newest first */
{
    int n = 0;
    for (int i = 0; i < MAX_CKPT; i++) if (s->ck[i].used) idx[n++] = i;
    for (int i = 1; i < n; i++) {
        int x = idx[i], j = i - 1;
        while (j >= 0 && s->ck[idx[j]].id < s->ck[x].id) { idx[j + 1] = idx[j]; j--; }
        idx[j + 1] = x;
    }
    return n;
}

static int verify(void)
{
    if (!tree_matches(&v->live, &M->live, "live")) return 0;
    RootEntry l[MAX_CKPT];
    int idx[MAX_CKPT];
    int n = ckpt_list(v, l), mn = sort_ids(M, idx);
    if (n != mn) FAIL("%d checkpoints, expected %d", n, mn);
    for (int i = 0; i < n; i++) {
        const MCkpt *c = &M->ck[idx[i]];
        if (l[i].id != c->id || l[i].kind != c->kind || l[i].pair != c->pair || strcmp(l[i].name, c->name))
            FAIL("checkpoint %d back: got id %u %s %s pair %u, expected id %u %s %s pair %u", i + 1,
                 l[i].id, ckpt_kind_name(l[i].kind), l[i].name, l[i].pair,
                 c->id, ckpt_kind_name(c->kind), c->name, c->pair);
        CowTree t = vol_tree(v, l[i].root);
        char what[64];
        snprintf(what, sizeof what, "checkpoint %s", c->name);
        if (!tree_matches(&t, &c->fs, what)) return 0;
    }
    if (v->next_id != M->next_id) FAIL("next id %u, expected %u", v->next_id, M->next_id);
    int distinct = 0;                         /* open orphans in the live tree */
    for (int i = 0; i < nfd; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++) dup |= fd_slot[j] == fd_slot[i];
        distinct += !dup;
    }
    if (fs_orphan_count(&v->live) != distinct) FAIL("%d orphans, expected %d", fs_orphan_count(&v->live), distinct);
    int bad = vol_check(v);
    if (bad) FAIL("vol_check found %d wrong refcounts", bad);
    return 1;
}

/* ---------------- model helpers ---------------- */

static MCkpt *m_find_id(uint32_t id)
{
    for (int i = 0; i < MAX_CKPT; i++) if (M->ck[i].used && M->ck[i].id == id) return &M->ck[i];
    return NULL;
}
static int m_count(void) { int n = 0; for (int i = 0; i < MAX_CKPT; i++) n += M->ck[i].used; return n; }

static void m_drop(MCkpt *c)
{
    if (c->pair) { MCkpt *p = m_find_id(c->pair); if (p) p->pair = 0; }
    memset(c, 0, sizeof *c);
}

static int m_take(uint32_t kind, const char *name, uint32_t pair)
{
    for (int i = 0; i < MAX_CKPT; i++) {
        MCkpt *c = &M->ck[i];
        if (c->used) continue;
        c->used = 1; c->id = M->next_id++; c->kind = kind; c->pair = pair;
        if (name) snprintf(c->name, CKPT_NAME, "%s", name);
        else snprintf(c->name, CKPT_NAME, "%s-%u", ckpt_kind_name(kind), c->id);
        memcpy(&c->fs, &M->live, sizeof c->fs);
        return (int)c->id;
    }
    return -1;
}

static void m_rollback(MCkpt *target, int keep_newer)
{
    uint32_t id = target->id;
    memcpy(&M->live, &target->fs, sizeof M->live);
    if (!keep_newer)
        for (int i = 0; i < MAX_CKPT; i++)
            if (M->ck[i].used && M->ck[i].id > id) m_drop(&M->ck[i]);
}

static MCkpt *m_random_ckpt(void)
{
    int idx[MAX_CKPT], n = sort_ids(M, idx);
    return n ? &M->ck[idx[rnd((uint32_t)n)]] : NULL;
}

static void close_all_fds(void)
{
    for (int i = 0; i < nfd; i++) bfclose(fds[i]);
    nfd = 0;
}

static void commit_roots(void)   /* model of rec_commit's root list */
{
    State *oldest = roots[NROOTS - 1];
    memmove(&roots[1], &roots[0], (NROOTS - 1) * sizeof roots[0]);
    roots[0] = oldest;
    memcpy(roots[0], M, sizeof *M);
    if (nroots < (int)NROOTS) nroots++;
}

/* ---------------- the operations ---------------- */

static int diff_count;
static void count_cb(const char *file, int change, void *ctx) { (void)file; (void)change; (void)ctx; diff_count++; }

static void random_content(char *buf, uint32_t len)
{
    char base = (char)('A' + rnd(26));
    for (uint32_t i = 0; i < len; i++) buf[i] = (char)(base + (char)(i % 7));
}

static int op(void)
{
    op_name = "(no-op)";
    static char buf[FMAX];
    int f = (int)rnd(NF), g = (int)rnd(NF);
    char s[16];
    switch (rnd(22)) {
    case 0: case 1: case 2: {                    /* write a whole file */
        op_name = "write";
        uint32_t len = rnd(FMAX + 1);
        random_content(buf, len);
        if (rnd(4) == 0 && M->live.exists[f]) {  /* sometimes identical rewrite */
            len = M->live.len[f];
            memcpy(buf, M->live.data[f], len);
        }
        if (fs_write(v, fname[f], buf, len) < 0) FAIL("fs_write failed");
        M->live.exists[f] = 1; M->live.len[f] = len; memcpy(M->live.data[f], buf, len);
        break;
    }
    case 3: {                                    /* append via POSIX API */
        op_name = "append";
        uint32_t cur = M->live.exists[f] ? M->live.len[f] : 0;
        uint32_t len = rnd(FMAX - cur + 1);
        random_content(buf, len);
        int fd = bfopen(v, fname[f], BF_O_WRONLY | BF_O_CREAT | BF_O_APPEND);
        if (fd < 0) FAIL("bfopen failed");
        if (len && bfwrite(fd, buf, len) != (ssize_t)len) FAIL("bfwrite short");
        bfclose(fd);
        if (!M->live.exists[f]) { M->live.exists[f] = 1; M->live.len[f] = 0; }
        memcpy(M->live.data[f] + cur, buf, len);
        M->live.len[f] = cur + len;
        break;
    }
    case 4: {                                    /* delete */
        op_name = "delete";
        int r = fs_delete(v, fname[f]);
        if ((r == 0) != M->live.exists[f]) FAIL("delete returned %d", r);
        M->live.exists[f] = 0;
        break;
    }
    case 5: {                                    /* rename */
        op_name = "rename";
        int r = bfrename(v, fname[f], fname[g]);
        if (!M->live.exists[f]) { if (r == 0) FAIL("rename of missing file succeeded"); break; }
        if (r) FAIL("rename failed");
        if (f != g) {
            M->live.exists[g] = 1; M->live.len[g] = M->live.len[f];
            memcpy(M->live.data[g], M->live.data[f], M->live.len[f]);
            M->live.exists[f] = 0;
        }
        break;
    }
    case 6: {                                    /* reflink copy */
        op_name = "reflink";
        int r = dup_copy_file(v, fname[f], fname[g]);
        if (!M->live.exists[f] || f == g) { if (r == 0) FAIL("bad reflink succeeded"); break; }
        if (r) FAIL("reflink failed");
        M->live.exists[g] = 1; M->live.len[g] = M->live.len[f];
        memcpy(M->live.data[g], M->live.data[f], M->live.len[f]);
        break;
    }
    case 7: {                                    /* delete a file while it is open */
        op_name = "orphan";
        if (!M->live.exists[f] || nfd == NFD) break;
        int fd = bfopen(v, fname[f], BF_O_RDWR);
        if (fd < 0) FAIL("bfopen failed");
        int slot = fs_lookup(&v->live, fname[f], NULL);
        if (bfunlink(v, fname[f])) FAIL("unlink failed");
        fds[nfd] = fd; fd_slot[nfd] = slot;
        fd_content.len[nfd] = M->live.len[f];
        memcpy(fd_content.data[nfd], M->live.data[f], M->live.len[f]);
        nfd++;
        M->live.exists[f] = 0;
        break;
    }
    case 8: {                                    /* read through an orphan fd, maybe close */
        op_name = "orphan read/close";
        if (!nfd) break;
        int i = (int)rnd((uint32_t)nfd);
        bflseek(fds[i], 0, BF_SEEK_SET);
        ssize_t r = bfread(fds[i], buf, FMAX);
        if (r != (ssize_t)fd_content.len[i] || memcmp(buf, fd_content.data[i], fd_content.len[i]))
            FAIL("orphan fd read %ld bytes, expected %u", (long)r, fd_content.len[i]);
        if (rnd(2)) {
            bfclose(fds[i]);
            fds[i] = fds[nfd - 1]; fd_slot[i] = fd_slot[nfd - 1];
            fd_content.len[i] = fd_content.len[nfd - 1];
            memcpy(fd_content.data[i], fd_content.data[nfd - 1], fd_content.len[nfd - 1]);
            nfd--;
        }
        break;
    }
    case 9: {                                    /* manual checkpoint */
        op_name = "checkpoint";
        snprintf(s, sizeof s, "m%u", rnd(40));
        int dup = 0;
        for (int i = 0; i < MAX_CKPT; i++) dup |= M->ck[i].used && !strcmp(M->ck[i].name, s);
        int r = ckpt_create(v, s);
        int want = (dup || m_count() == MAX_CKPT) ? -1 : m_take(CKPT_MANUAL, s, 0);
        if (r != want) FAIL("ckpt_create returned %d, expected %d", r, want);
        break;
    }
    case 10: {                                   /* auto checkpoint with retention */
        op_name = "auto";
        int keep = (int)rnd(5);
        for (;;) {
            int idx[MAX_CKPT], n = sort_ids(M, idx), autos = 0, oldest = -1;
            for (int i = 0; i < n; i++) if (M->ck[idx[i]].kind == CKPT_AUTO) { autos++; oldest = idx[i]; }
            if (oldest < 0 || !((keep > 0 && autos >= keep) || n == MAX_CKPT)) break;
            m_drop(&M->ck[oldest]);
        }
        int want = m_take(CKPT_AUTO, NULL, 0);
        int r = ckpt_auto(v, keep);
        if (r != want) FAIL("ckpt_auto returned %d, expected %d", r, want);
        break;
    }
    case 11: {                                   /* pre */
        op_name = "pre";
        int want = m_take(CKPT_PRE, NULL, 0), r = ckpt_pre(v);
        if (r != want) FAIL("ckpt_pre returned %d, expected %d", r, want);
        break;
    }
    case 12: {                                   /* post for a random checkpoint id */
        op_name = "post";
        MCkpt *p = m_random_ckpt();
        if (!p) break;
        uint32_t pid = p->id;
        int ok = p->kind == CKPT_PRE && p->pair == 0;
        int want = ok ? m_take(CKPT_POST, NULL, pid) : -1;
        if (ok && want > 0) m_find_id(pid)->pair = (uint32_t)want;
        int r = ckpt_post(v, (int)pid);
        if (r != want) FAIL("ckpt_post(%u) returned %d, expected %d", pid, r, want);
        break;
    }
    case 13: {                                   /* delete a checkpoint */
        op_name = "ckpt delete";
        MCkpt *c = m_random_ckpt();
        if (!c) break;
        snprintf(s, sizeof s, "%u", c->id);
        if (ckpt_delete(v, s)) FAIL("ckpt_delete failed");
        m_drop(c);
        break;
    }
    case 14: {                                   /* delete all of a kind */
        if (rnd(4)) break;
        op_name = "ckpt delete kind";
        uint32_t k = rnd(4);
        int want = 0;
        for (int i = 0; i < MAX_CKPT; i++) if (M->ck[i].used && M->ck[i].kind == k) { m_drop(&M->ck[i]); want++; }
        int r = ckpt_delete_kind(v, (CkptKind)k);
        if (r != want) FAIL("deleted %d, expected %d", r, want);
        break;
    }
    case 15: case 16: {                          /* rollback N back */
        op_name = "rollback N";
        int idx[MAX_CKPT], n = sort_ids(M, idx);
        int N = (int)rnd((uint32_t)n + 2), keep = (int)rnd(2);   /* sometimes out of range */
        close_all_fds();
        int r = ckpt_rollback_back(v, N, keep);
        if (N < 1 || N > n) { if (r == 0) FAIL("rollback %d of %d succeeded", N, n); break; }
        if (r) FAIL("rollback %d failed", N);
        m_rollback(&M->ck[idx[N - 1]], keep);
        break;
    }
    case 17: {                                   /* undo to a pre (or a wrong id) */
        op_name = "undo";
        MCkpt *c = m_random_ckpt();
        if (!c) break;
        close_all_fds();
        int r = ckpt_undo(v, (int)c->id);
        if (c->kind != CKPT_PRE) { if (r == 0) FAIL("undo to non-pre succeeded"); break; }
        if (r) FAIL("undo failed");
        m_rollback(c, 1);
        break;
    }
    case 18: {                                   /* diff two checkpoints, or vs live */
        op_name = "diff";
        MCkpt *a = m_random_ckpt(), *b = rnd(3) ? m_random_ckpt() : NULL;
        if (!a) break;
        const FileSet *A = &a->fs, *B = b ? &b->fs : &M->live;
        int want = 0;
        for (int i = 0; i < NF; i++) {
            if (A->exists[i] != B->exists[i]) want++;
            else if (A->exists[i] && (A->len[i] != B->len[i] || memcmp(A->data[i], B->data[i], A->len[i]))) want++;
        }
        char as[12], bs[12];
        snprintf(as, sizeof as, "%u", a->id);
        if (b) snprintf(bs, sizeof bs, "%u", b->id);
        diff_count = 0;
        int r = ckpt_diff(v, as, b ? bs : NULL, count_cb, NULL);
        if (r != want || diff_count != want) FAIL("diff: %d changes, expected %d", r, want);
        break;
    }
    case 19: {                                   /* commit */
        op_name = "commit";
        rec_commit(v);
        commit_roots();
        break;
    }
    case 20: {                                   /* crash (maybe in the middle of a commit), mount */
        op_name = "crash";
        /* the newest generation on disk (after a backup mount it is newer
         * than v->generation): a commit that lands gets a higher one */
        Superblock sb;
        if (rec_read_super(disk, &sb) < 0) FAIL("no valid superblock");
        uint64_t g0 = sb.roots[0].generation;
        int during_commit = (int)rnd(2);
        State *candidate = NULL;
        if (during_commit) {
            op_name = "crash during commit";
            static State tmp;
            memcpy(&tmp, M, sizeof tmp);
            candidate = &tmp;
            faultdisk_arm(disk, (long)rnd(8), (int)rnd(2));
            rec_commit(v);
        }
        vol_free(v);                             /* crash: fds die with it */
        nfd = 0;
        faultdisk_arm(disk, -1, 0);
        if (rec_mount(disk, &v) < 0) { v = NULL; FAIL("mount failed"); }
        if (during_commit && v->generation > g0) {
            memcpy(M, candidate, sizeof *M);     /* the commit made it */
            commit_roots();
        } else {
            memcpy(M, roots[0], sizeof *M);
        }
        break;
    }
    case 21: {                                   /* crash and mount an older commit */
        op_name = "mount backup";
        int back = (int)rnd((uint32_t)nroots);
        vol_free(v);
        nfd = 0;
        MountInfo mi;
        if (rec_mount_ex(disk, &v, back, &mi) < 0) { v = NULL; FAIL("mount %d back failed", back); }
        if (mi.root_used != back) FAIL("used root %d, wanted %d", mi.root_used, back);
        memcpy(M, roots[back], sizeof *M);
        break;
    }
    }
    return verify();
}


static int check_diffs(void)
{
    op_name = "diff";
    int idx[MAX_CKPT], n = sort_ids(M, idx);
    for (int i = 0; i < n; i++) {
        for (int j = -1; j < n; j++) {
            const FileSet *A = &M->ck[idx[i]].fs, *B = j < 0 ? &M->live : &M->ck[idx[j]].fs;
            int want = 0;
            for (int k = 0; k < NF; k++) {
                if (A->exists[k] != B->exists[k]) want++;
                else if (A->exists[k] && (A->len[k] != B->len[k] || memcmp(A->data[k], B->data[k], A->len[k]))) want++;
            }
            char as[12], bs[12];
            snprintf(as, sizeof as, "%u", M->ck[idx[i]].id);
            if (j >= 0) snprintf(bs, sizeof bs, "%u", M->ck[idx[j]].id);
            diff_count = 0;
            int r = ckpt_diff(v, as, j < 0 ? NULL : bs, count_cb, NULL);
            if (r != want || diff_count != want)
                FAIL("diff %s vs %s: %d changes, expected %d", as, j < 0 ? "live" : bs, r, want);
        }
    }
    return 1;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int seeds = argc > 1 ? atoi(argv[1]) : 200;
    long ops = argc > 2 ? atol(argv[2]) : 400;
    M = calloc(1, sizeof *M);
    for (int i = 0; i < (int)NROOTS; i++) roots[i] = calloc(1, sizeof(State));
    long total = 0, crashes = 0;

    for (seed_no = 1; seed_no <= seeds && failures == 0; seed_no++) {
        rng = (unsigned long)seed_no * 2654435761UL;
        inner = ramdisk_create();
        disk = faultdisk_create(inner);
        v = rec_format(disk);
        memset(M, 0, sizeof *M);
        M->next_id = 1;
        nroots = 0;
        commit_roots();                          /* the format commit */
        nfd = 0;
        for (op_no = 1; op_no <= ops && failures == 0; op_no++) {
            int ok = op();
            if (getenv("TRACE")) {
                printf("s%d op %ld %-20s gen %llu files:", seed_no, op_no, op_name, (unsigned long long)v->generation);
                for (int i = 0; i < NF; i++) if (M->live.exists[i]) printf(" %s", fname[i]);
                printf("  nroots %d\n", nroots);
            }
            if (!ok) break;
            if (op_name[0] == 'c' && strstr(op_name, "crash")) crashes++;
            if (op_no % 50 == 0 && !check_diffs()) break;
            total++;
        }
        if (v) close_all_fds();
        vol_free(v);
        disk_destroy(disk);
        disk_destroy(inner);
    }
    if (failures) { printf("stress test FAILED\n"); return 1; }
    printf("stress test passed: %d seeds, %ld random operations (%ld crashes), "
           "every one checked against the model\n", seeds, total, crashes);
    return 0;
}
