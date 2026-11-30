/* tests.c - automated tests for core + all three features. */
#include <stdio.h>
#include <string.h>
#include "fs.h"
#include "checkpoint.h"
#include "duplication.h"
#include "recovery.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static int read_eq(const CowTree *t, const char *name, const char *want)
{
    char buf[MAX_FILE_SIZE + 1];
    long n = fs_read(t, name, buf, MAX_FILE_SIZE);
    if (n < 0) return want == NULL;
    buf[n] = 0;
    return want && strcmp(buf, want) == 0;
}

static void test_files(void)
{
    puts("files and inodes");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    CHECK(fs_write(v, "a.txt", "hello", 5) == 1);
    CHECK(fs_write(v, "b.txt", "world", 5) == 1);
    CHECK(read_eq(&v->live, "a.txt", "hello"));
    FsEntry ino;
    CHECK(fs_lookup(&v->live, "b.txt", &ino) == 1 && ino.inode.ino == 258 && ino.inode.size == 5);
    CHECK(fs_write(v, "a.txt", "hello", 5) == 0);          /* unchanged: no write */
    CHECK(fs_write(v, "a.txt", "HELLO again", 11) == 1);
    CHECK(read_eq(&v->live, "a.txt", "HELLO again"));

    static char big[3 * BLOCK_SIZE + 10];                   /* multi-page file */
    for (unsigned i = 0; i < sizeof big; i++) big[i] = (char)('a' + i % 26);
    CHECK(fs_write(v, "big", big, sizeof big) == 4);
    char out[sizeof big];
    CHECK(fs_read(&v->live, "big", out, sizeof out) == (long)sizeof big && memcmp(out, big, sizeof big) == 0);

    CHECK(fs_delete(v, "b.txt") == 0);
    CHECK(fs_lookup(&v->live, "b.txt", NULL) == -1);
    FsEntry list[MAXDENTRIES];
    CHECK(fs_list(&v->live, list) == 2);
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

static void test_checkpoints(void)
{
    puts("checkpoints: create, read, rollback N back, delete");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    char name[16], text[32];
    for (int i = 1; i <= 5; i++) {                  /* v1..v5, checkpoint each */
        snprintf(text, sizeof text, "version %d", i);
        fs_write(v, "notes.txt", text, (uint32_t)strlen(text));
        snprintf(name, sizeof name, "c%d", i);
        CHECK(ckpt_create(v, name) > 0);
    }
    fs_write(v, "notes.txt", "version 6", 9);
    CHECK(vol_check(v) == 0);

    CowTree t;
    CHECK(ckpt_read(v, "c2", &t) == 0 && read_eq(&t, "notes.txt", "version 2"));

    RootEntry list[MAX_CKPT];
    CHECK(ckpt_list(v, list) == 5 && strcmp(list[0].name, "c5") == 0);

    CHECK(ckpt_rollback_back(v, 3, 1) == 0);        /* 3 back = c3 */
    CHECK(read_eq(&v->live, "notes.txt", "version 3"));
    CHECK(vol_check(v) == 0);
    CHECK(ckpt_rollback(v, "c5", 1) == 0);          /* roll forward again */
    CHECK(read_eq(&v->live, "notes.txt", "version 5"));
    CHECK(ckpt_rollback_back(v, 4, 0) == 0);        /* to c2, drop c3..c5 */
    CHECK(read_eq(&v->live, "notes.txt", "version 2"));
    CHECK(ckpt_list(v, list) == 2);

    fs_write(v, "notes.txt", "after rollback", 14);  /* checkpoint unaffected */
    CHECK(ckpt_read(v, "c2", &t) == 0 && read_eq(&t, "notes.txt", "version 2"));
    CHECK(ckpt_delete(v, "c1") == 0 && ckpt_delete(v, "c2") == 0);
    CHECK(vol_check(v) == 0);
    CHECK(ckpt_rollback_back(v, 1, 1) == -1);

    vol_free(v); disk_destroy(d);
}


static void test_posix(void)
{
    puts("posix api: open/write/lseek/read/rename/unlink");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    int fd = bfopen(v, "log", BF_O_RDWR | BF_O_CREAT);
    CHECK(fd >= 0);
    CHECK(bfwrite(fd, "hello world", 11) == 11);
    CHECK(bflseek(fd, 6, BF_SEEK_SET) == 6);
    CHECK(bfwrite(fd, "WORLD", 5) == 5);
    CHECK(bflseek(fd, 0, BF_SEEK_SET) == 0);
    char buf[32] = {0};
    CHECK(bfread(fd, buf, sizeof buf) == 11 && strcmp(buf, "hello WORLD") == 0);
    CHECK(bfclose(fd) == 0);

    fd = bfopen(v, "log", BF_O_WRONLY | BF_O_APPEND);   /* append across a page */
    static char chunk[BLOCK_SIZE];
    memset(chunk, 'z', sizeof chunk);
    CHECK(bfwrite(fd, chunk, sizeof chunk) == (long)sizeof chunk);
    bfclose(fd);
    FsEntry e;
    CHECK(fs_lookup(&v->live, "log", &e) >= 0 && e.inode.size == 11 + BLOCK_SIZE);

    CHECK(bfrename(v, "log", "log.old") == 0);
    CHECK(fs_lookup(&v->live, "log", NULL) == -1 && fs_lookup(&v->live, "log.old", NULL) >= 0);
    CHECK(bfopen(v, "missing", BF_O_RDONLY) == -1);
    CHECK(bfunlink(v, "log.old") == 0 && fs_lookup(&v->live, "log.old", NULL) == -1);
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

static int ndiff, diff_kinds[3];
static void count_diff(const char *f, int change, void *ctx) { (void)f; (void)ctx; ndiff++; diff_kinds[change]++; }

static void test_checkpoint_kinds(void)
{
    puts("checkpoint kinds: manual, auto with retention, pre/post + undo, diff");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    fs_write(v, "a", "one", 3);
    CHECK(ckpt_create(v, "base") > 0);
    CHECK(ckpt_create(v, "base") == -1);              /* names are unique */
    CHECK(ckpt_create(v, "42") == -1);                /* looks like an id */
    CHECK(ckpt_create(v, "auto-9") == -1);            /* reserved prefix */

    /* AUTO: keep only the newest 3 */
    char t[8];
    for (int i = 0; i < 6; i++) {
        snprintf(t, sizeof t, "a%d", i);
        fs_write(v, "a", t, (uint32_t)strlen(t));
        CHECK(ckpt_auto(v, 3) > 0);
    }
    RootEntry l[MAX_CKPT];
    int n = ckpt_list(v, l), autos = 0;
    for (int i = 0; i < n; i++) autos += l[i].kind == CKPT_AUTO;
    CHECK(autos == 3 && n == 4);
    CHECK(l[0].kind == CKPT_AUTO && read_eq(&(CowTree){ d, v->alloc, l[0].root }, "a", "a5"));
    CHECK(vol_check(v) == 0);

    /* PRE / POST around an operation */
    int pre = ckpt_pre(v);
    fs_write(v, "a", "changed by op", 13);
    fs_write(v, "new", "x", 1);
    fs_write(v, "a", "op result", 9);
    int post = ckpt_post(v, pre);
    CHECK(pre > 0 && post > 0);
    CHECK(ckpt_post(v, pre) == -1);                   /* already paired */
    char pre_s[8], post_s[8];
    snprintf(pre_s, sizeof pre_s, "%d", pre);
    snprintf(post_s, sizeof post_s, "%d", post);
    CHECK(ckpt_find(v, pre_s)->pair == (uint32_t)post);

    ndiff = 0; memset(diff_kinds, 0, sizeof diff_kinds);
    CHECK(ckpt_diff(v, pre_s, post_s, count_diff, NULL) == 2);
    CHECK(diff_kinds[CKPT_ADDED] == 1 && diff_kinds[CKPT_MODIFIED] == 1);
    CHECK(ckpt_diff(v, post_s, NULL, count_diff, NULL) == 0);   /* live == post */

    CHECK(ckpt_undo(v, pre) == 0);
    CHECK(read_eq(&v->live, "a", "a5") && fs_lookup(&v->live, "new", NULL) == -1);
    CHECK(ckpt_undo(v, post) == -1);                  /* only a PRE can be undone to */

    /* N back works across kinds: 1 back = post, 2 back = pre ... */
    CHECK(ckpt_rollback_back(v, 1, 1) == 0 && read_eq(&v->live, "a", "op result"));
    CHECK(ckpt_rollback(v, "base", 1) == 0 && read_eq(&v->live, "a", "one"));

    CHECK(ckpt_delete(v, pre_s) == 0 && ckpt_find(v, post_s)->pair == 0);
    CHECK(ckpt_delete_kind(v, CKPT_AUTO) == 3);
    CHECK(vol_check(v) == 0);

    rec_commit(v);                                    /* kinds survive a remount */
    vol_free(v);
    CHECK(rec_mount(d, &v) == 0);
    n = ckpt_list(v, l);
    CHECK(n == 2 && l[0].kind == CKPT_POST && l[1].kind == CKPT_MANUAL);
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

/* ---- thorough per-kind checkpoint tests ---- */
static char idbuf[12];
static const char *ids(int id) { snprintf(idbuf, sizeof idbuf, "%d", id); return idbuf; }
static int count_kind(Volume *v, CkptKind k)
{
    RootEntry l[MAX_CKPT];
    int n = ckpt_list(v, l), c = 0;
    for (int i = 0; i < n; i++) c += l[i].kind == (uint32_t)k;
    return c;
}

static void test_manual_ckpt(void)
{
    puts("manual checkpoints: isolation, names/ids, rollback-drop, table full");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    fs_write(v, "f", "orig", 4);
    int id = ckpt_create(v, "m1");
    CHECK(id == 1 && ckpt_find(v, "m1") == ckpt_find(v, "1"));
    CHECK(ckpt_find(v, "m1")->kind == CKPT_MANUAL);

    uint32_t used = alloc_used(v->alloc);
    CHECK(ckpt_create(v, "m2") > 0);                 /* 0 blocks for a checkpoint */
    CHECK(alloc_used(v->alloc) == used);

    fs_write(v, "f", "changed", 7);                  /* live changes ... */
    fs_delete(v, "f");
    fs_write(v, "g", "new", 3);
    CowTree t;                                       /* ... checkpoint does not */
    CHECK(ckpt_read(v, "m1", &t) == 0 && read_eq(&t, "f", "orig"));
    CHECK(fs_lookup(&t, "g", NULL) == -1);

    CHECK(ckpt_create(v, "") == -1 && ckpt_create(v, "pre-1") == -1 && ckpt_create(v, "post-x") == -1);
    CHECK(ckpt_create(v, "0123456789012345678901234567890123") == -1);   /* too long */
    CHECK(ckpt_find(v, "nope") == NULL && ckpt_rollback(v, "nope", 1) == -1);

    CHECK(ckpt_create(v, "m3") > 0);
    CHECK(ckpt_rollback(v, "m1", 0) == 0);           /* drop newer m2, m3 */
    CHECK(ckpt_find(v, "m2") == NULL && ckpt_find(v, "m3") == NULL && ckpt_find(v, "m1"));
    CHECK(read_eq(&v->live, "f", "orig") && fs_lookup(&v->live, "g", NULL) == -1);
    CHECK(vol_check(v) == 0);

    char nm[8];                                      /* fill the table */
    int made = 1;
    for (int i = 0; i < MAX_CKPT + 3; i++) {
        snprintf(nm, sizeof nm, "x%d", i);
        if (ckpt_create(v, nm) > 0) made++;
    }
    CHECK(made == MAX_CKPT);
    CHECK(ckpt_pre(v) == -1);                        /* full for other kinds too */
    CHECK(ckpt_delete_kind(v, CKPT_MANUAL) == MAX_CKPT);
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

static void test_auto_ckpt(void)
{
    puts("auto checkpoints: retention, unlimited, table full, manual untouched");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    CHECK(ckpt_create(v, "keepme") > 0);
    char t[8];
    for (int i = 1; i <= 10; i++) {                  /* keep newest 3 */
        snprintf(t, sizeof t, "v%d", i);
        fs_write(v, "f", t, (uint32_t)strlen(t));
        CHECK(ckpt_auto(v, 3) > 0);
        CHECK(count_kind(v, CKPT_AUTO) == (i < 3 ? i : 3));
        CHECK(vol_check(v) == 0);
    }
    RootEntry l[MAX_CKPT];
    int n = ckpt_list(v, l);
    CHECK(n == 4 && ckpt_find(v, "keepme"));         /* manual survived */
    CowTree c;                                       /* newest three: v10 v9 v8 */
    for (int i = 0; i < 3; i++) {
        snprintf(t, sizeof t, "v%d", 10 - i);
        c = vol_tree(v, l[i].root);
        CHECK(l[i].kind == CKPT_AUTO && read_eq(&c, "f", t));
        snprintf(t, sizeof t, "auto-%u", l[i].id);
        CHECK(strcmp(l[i].name, t) == 0);
    }
    CHECK(ckpt_delete_kind(v, CKPT_AUTO) == 3);

    for (int i = 0; i < MAX_CKPT + 5; i++)           /* keep = 0: no limit, */
        CHECK(ckpt_auto(v, 0) > 0);                  /* but table full -> oldest auto goes */
    CHECK(count_kind(v, CKPT_AUTO) == MAX_CKPT - 1 && ckpt_find(v, "keepme"));
    CHECK(vol_check(v) == 0);

    ckpt_delete_kind(v, CKPT_AUTO);                  /* full of manual: auto fails */
    for (int i = 0; i < MAX_CKPT - 1; i++) { snprintf(t, sizeof t, "k%d", i); ckpt_create(v, t); }
    CHECK(ckpt_auto(v, 2) == -1);
    vol_free(v); disk_destroy(d);
}

static void test_prepost_ckpt(void)
{
    puts("pre/post checkpoints: pairing, diff kinds, undo, unlink on delete, nesting");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    fs_write(v, "keep", "same", 4);
    fs_write(v, "edit", "before", 6);
    fs_write(v, "gone", "bye", 3);

    int pre = ckpt_pre(v);
    CHECK(pre > 0 && ckpt_find(v, ids(pre))->kind == CKPT_PRE);
    char pres[12]; strcpy(pres, ids(pre));
    CHECK(strncmp(ckpt_find(v, pres)->name, "pre-", 4) == 0);

    fs_write(v, "edit", "after", 5);
    fs_delete(v, "gone");
    fs_write(v, "born", "hi", 2);
    fs_write(v, "keep", "same", 4);                  /* rewrite, identical bytes */

    /* nested pair inside the first */
    int pre2 = ckpt_pre(v);
    fs_write(v, "born", "hi there", 8);
    int post2 = ckpt_post(v, pre2);
    CHECK(post2 > 0);

    int post = ckpt_post(v, pre);
    char posts[12]; strcpy(posts, ids(post));
    CHECK(post > 0 && ckpt_find(v, posts)->kind == CKPT_POST);
    CHECK(ckpt_find(v, posts)->pair == (uint32_t)pre && ckpt_find(v, pres)->pair == (uint32_t)post);
    CHECK(ckpt_post(v, pre) == -1);                  /* already paired */
    CHECK(ckpt_post(v, post) == -1);                 /* a post is not a pre */
    CHECK(ckpt_post(v, 999) == -1);

    ndiff = 0; memset(diff_kinds, 0, sizeof diff_kinds);
    CHECK(ckpt_diff(v, pres, posts, count_diff, NULL) == 3);
    CHECK(diff_kinds[CKPT_ADDED] == 1 && diff_kinds[CKPT_REMOVED] == 1 && diff_kinds[CKPT_MODIFIED] == 1);
    ndiff = 0; memset(diff_kinds, 0, sizeof diff_kinds);
    CHECK(ckpt_diff(v, posts, pres, count_diff, NULL) == 3);   /* reversed */
    CHECK(diff_kinds[CKPT_ADDED] == 1 && diff_kinds[CKPT_REMOVED] == 1);
    CHECK(ckpt_diff(v, pres, pres, count_diff, NULL) == 0);
    CHECK(ckpt_diff(v, "nope", NULL, count_diff, NULL) == -1);

    CHECK(ckpt_undo(v, post) == -1 && ckpt_undo(v, 999) == -1);
    CHECK(ckpt_undo(v, pre) == 0);
    CHECK(read_eq(&v->live, "edit", "before") && read_eq(&v->live, "gone", "bye"));
    CHECK(fs_lookup(&v->live, "born", NULL) == -1);
    CHECK(ckpt_find(v, posts) != NULL);              /* undo keeps the post */
    CHECK(ckpt_rollback(v, posts, 1) == 0 && read_eq(&v->live, "born", "hi there")); /* redo */

    CHECK(ckpt_delete(v, posts) == 0 && ckpt_find(v, pres)->pair == 0);
    CHECK(ckpt_post(v, pre) > 0);                    /* unpaired again: re-pair */
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

static void test_rollback_n_mixed(void)
{
    puts("rollback N back across mixed kinds, every N, forward again");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    const char *want[8];
    char vals[8][8];
    /* create: manual, auto, pre, post, manual, auto  (content v1..v6) */
    for (int i = 0; i < 6; i++) {
        snprintf(vals[i], sizeof vals[i], "v%d", i + 1);
        fs_write(v, "f", vals[i], 2);
        int pre = 0;
        switch (i) {
        case 0: ckpt_create(v, "m-a"); break;
        case 1: ckpt_auto(v, 0); break;
        case 2: pre = ckpt_pre(v); (void)pre; break;
        case 3: ckpt_post(v, 3); break;
        case 4: ckpt_create(v, "m-b"); break;
        case 5: ckpt_auto(v, 0); break;
        }
        want[5 - i] = vals[i];                       /* N back = want[N-1] */
    }
    fs_write(v, "f", "live", 4);
    for (int n = 1; n <= 6; n++) {                   /* every N, in any order */
        CHECK(ckpt_rollback_back(v, n, 1) == 0);
        CHECK(read_eq(&v->live, "f", want[n - 1]));
        CHECK(vol_check(v) == 0);
    }
    for (int n = 6; n >= 1; n--) {
        CHECK(ckpt_rollback_back(v, n, 1) == 0 && read_eq(&v->live, "f", want[n - 1]));
    }
    CHECK(ckpt_rollback_back(v, 0, 1) == -1 && ckpt_rollback_back(v, 7, 1) == -1);
    CHECK(ckpt_rollback_back(v, 4, 0) == 0);         /* drop the 3 newer */
    RootEntry l[MAX_CKPT];
    CHECK(ckpt_list(v, l) == 3 && read_eq(&v->live, "f", "v3"));
    CHECK(ckpt_find(v, "3")->pair == 0);             /* its post was dropped: unlinked */
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

static void test_ckpt_persistence(void)
{
    puts("all kinds survive commit + crash + mount; uncommitted ones vanish");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    fs_write(v, "f", "c0", 2);
    ckpt_create(v, "man");
    ckpt_auto(v, 2);
    int pre = ckpt_pre(v);
    fs_write(v, "f", "c1", 2);
    int post = ckpt_post(v, pre);
    rec_commit(v);

    ckpt_create(v, "uncommitted");                   /* lost in the crash */
    ckpt_delete(v, "man");                           /* undone by the crash */
    fs_write(v, "f", "lost", 4);
    vol_free(v);

    CHECK(rec_mount(d, &v) == 0);
    CHECK(ckpt_find(v, "man") && !ckpt_find(v, "uncommitted"));
    CHECK(count_kind(v, CKPT_AUTO) == 1);
    char pres[12]; strcpy(pres, ids(pre));
    CHECK(ckpt_find(v, pres)->pair == (uint32_t)post);
    CHECK(read_eq(&v->live, "f", "c1"));
    CHECK(ckpt_undo(v, pre) == 0 && read_eq(&v->live, "f", "c0"));
    CHECK(ckpt_create(v, "after") == post + 1);      /* ids continue after a remount */
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

static void test_duplication(void)
{
    puts("duplication: reflink copy shares blocks, splits on write");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    fs_write(v, "a", "original data", 13);
    CHECK(dup_copy_file(v, "a", "b") == 0);
    uint32_t blk = cowtree_get(&v->live, fs_data_page(0, 0));
    CHECK(blk == cowtree_get(&v->live, fs_data_page(1, 0)));
    CHECK(alloc_refs(v->alloc, blk) == 2);
    CHECK(read_eq(&v->live, "b", "original data"));
    fs_write(v, "b", "changed", 7);
    CHECK(alloc_refs(v->alloc, blk) == 1);
    CHECK(read_eq(&v->live, "a", "original data"));
    CHECK(read_eq(&v->live, "b", "changed"));
    CHECK(vol_check(v) == 0);

    CHECK(ckpt_create(v, "snap") > 0);              /* works with checkpoints */
    dup_copy_file(v, "a", "c");
    fs_delete(v, "a");
    CHECK(read_eq(&v->live, "c", "original data"));
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

static void test_recovery(void)
{
    puts("recovery: crash test, torn superblock, file disk");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    fs_write(v, "keep", "committed", 9);
    CHECK(ckpt_create(v, "cp") > 0);
    rec_commit(v);
    uint64_t gen = v->generation;

    fs_write(v, "keep", "NOT committed", 13);       /* change things ... */
    fs_write(v, "lost", "gone", 4);
    ckpt_delete(v, "cp");
    for (int i = 0; i < 20; i++) fs_write(v, "churn", "x", 1 + (uint32_t)i);
    vol_free(v);                                    /* ... crash */

    CHECK(rec_mount(d, &v) == 0);
    CHECK(v->generation == gen);
    CHECK(read_eq(&v->live, "keep", "committed"));
    CHECK(fs_lookup(&v->live, "lost", NULL) == -1);
    CowTree t;
    CHECK(ckpt_read(v, "cp", &t) == 0 && read_eq(&t, "keep", "committed"));
    CHECK(vol_check(v) == 0);

    uint8_t junk[BLOCK_SIZE];                       /* corrupt primary superblock */
    memset(junk, 0xAB, sizeof junk);
    disk_write(d, SB_PRIMARY, junk);
    vol_free(v);
    CHECK(rec_mount(d, &v) == 1);                   /* mirror used */
    CHECK(read_eq(&v->live, "keep", "committed"));
    rec_commit(v);                                  /* repairs the primary */
    vol_free(v);
    CHECK(rec_mount(d, &v) == 0);
    vol_free(v); disk_destroy(d);

    const char *path = "build/test_disk.img";       /* real file, real restart */
    remove(path);
    int existed;
    d = filedisk_open(path, &existed);
    CHECK(!existed);
    v = rec_format(d);
    fs_write(v, "persist", "on disk", 7);
    rec_commit(v);
    vol_free(v); disk_destroy(d);
    d = filedisk_open(path, &existed);
    CHECK(existed && rec_mount(d, &v) == 0);
    CHECK(read_eq(&v->live, "persist", "on disk"));
    vol_free(v); disk_destroy(d);
    remove(path);

    Disk *blank = ramdisk_create();
    CHECK(rec_mount(blank, &v) == -1);
    disk_destroy(blank);
}

static void test_orphans(void)
{
    puts("recovery: orphans (file deleted while open)");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);
    MountInfo mi;

    /* 1. unlink while open: still readable, slot not reused */
    fs_write(v, "open.txt", "hello", 5);
    int fd = bfopen(v, "open.txt", BF_O_RDWR);
    CHECK(fd >= 0 && bfunlink(v, "open.txt") == 0);
    CHECK(fs_lookup(&v->live, "open.txt", NULL) == -1);       /* name gone */
    CHECK(fs_orphan_count(&v->live) == 1);
    fs_write(v, "other.txt", "other file", 10);               /* must get another inode */
    char b[16] = {0};
    CHECK(bfread(fd, b, 15) == 5 && strcmp(b, "hello") == 0);
    CHECK(bfwrite(fd, " world", 6) == 6);                     /* still writable */
    CHECK(vol_check(v) == 0);

    /* 2. last close frees it */
    uint32_t used = alloc_used(v->alloc);
    CHECK(bfclose(fd) == 0);
    CHECK(fs_orphan_count(&v->live) == 0);
    rec_commit(v); rec_commit(v); rec_commit(v); rec_commit(v);  /* past the backup roots */
    CHECK(alloc_used(v->alloc) < used);
    CHECK(read_eq(&v->live, "other.txt", "other file"));

    /* 3. two descriptors: freed only after both close */
    fs_write(v, "two", "x", 1);
    int f1 = bfopen(v, "two", BF_O_RDONLY), f2 = bfopen(v, "two", BF_O_RDONLY);
    bfunlink(v, "two");
    bfclose(f1);
    CHECK(fs_orphan_count(&v->live) == 1);
    bfclose(f2);
    CHECK(fs_orphan_count(&v->live) == 0);

    /* 4. orphan committed, then crash: mount frees it */
    fs_write(v, "big", "lots of data", 12);
    fd = bfopen(v, "big", BF_O_RDONLY);
    bfunlink(v, "big");
    rec_commit(v);                         /* orphan recorded on disk */
    vol_free(v);                           /* crash: descriptor never closed */
    CHECK(rec_mount_ex(d, &v, 0, &mi) == 0);
    CHECK(mi.orphans_cleaned == 1 && fs_orphan_count(&v->live) == 0);
    CHECK(read_eq(&v->live, "other.txt", "other file"));
    CHECK(vol_check(v) == 0);
    rec_commit(v);
    vol_free(v);
    CHECK(rec_mount_ex(d, &v, 0, &mi) == 0 && mi.orphans_cleaned == 0);

    /* 5. a checkpoint holding an orphan: rolling back to it cleans it */
    fs_write(v, "snap", "s", 1);
    fd = bfopen(v, "snap", BF_O_RDONLY);
    bfunlink(v, "snap");
    ckpt_create(v, "with-orphan");
    bfclose(fd);
    CHECK(fs_orphan_count(&v->live) == 0);
    CowTree t;
    ckpt_read(v, "with-orphan", &t);
    CHECK(fs_orphan_count(&t) == 1);
    ckpt_rollback(v, "with-orphan", 1);
    CHECK(fs_orphan_count(&v->live) == 0);
    CHECK(vol_check(v) == 0);

    /* 6. deleting a closed file after a commit, then crash: it comes back */
    fs_write(v, "keep", "keep me", 7);
    rec_commit(v);
    fs_delete(v, "keep");
    static char junk[MAX_FILE_SIZE];
    for (int i = 0; i < 8; i++) {           /* try hard to reuse its blocks */
        char n[8]; snprintf(n, sizeof n, "j%d", i);
        memset(junk, 'a' + i, sizeof junk);
        fs_write(v, n, junk, sizeof junk);
    }
    vol_free(v);
    CHECK(rec_mount(d, &v) == 0 && read_eq(&v->live, "keep", "keep me"));
    CHECK(vol_check(v) == 0);
    vol_free(v); disk_destroy(d);
}

static void test_backup_roots(void)
{
    puts("recovery: backup roots (mount N commits back, fall back if damaged)");
    Disk *d = ramdisk_create();
    Volume *v = rec_format(d);                 /* gen 1: empty */
    MountInfo mi;
    fs_write(v, "f", "gen2", 4); rec_commit(v);
    fs_write(v, "f", "gen3", 4); ckpt_create(v, "c3"); rec_commit(v);
    fs_write(v, "f", "gen4", 4); rec_commit(v);
    static char junk[MAX_FILE_SIZE];           /* churn: must not touch old roots */
    for (int i = 0; i < 10; i++) { memset(junk, 'q', sizeof junk); fs_write(v, "junk", junk, sizeof junk - (uint32_t)i); }
    vol_free(v);

    Superblock sb;
    CHECK(rec_read_super(d, &sb) == 0 && sb.nroots == 4);
    CHECK(sb.roots[0].generation == 4 && sb.roots[3].generation == 1);
    uint32_t slots = 0;
    for (int i = 0; i < 4; i++) slots |= 1u << sb.roots[i].slot;
    CHECK(__builtin_popcount(slots) == 4);     /* each root has its own slot */

    const char *want[] = { "gen4", "gen3", "gen2" };
    for (int back = 0; back < 3; back++) {
        CHECK(rec_mount_ex(d, &v, back, &mi) == 0 && mi.root_used == back);
        CHECK(read_eq(&v->live, "f", want[back]));
        CHECK(vol_check(v) == 0);
        vol_free(v);
    }
    CHECK(rec_mount_ex(d, &v, 3, &mi) == 0 && fs_lookup(&v->live, "f", NULL) == -1);  /* gen 1 */
    vol_free(v);
    CHECK(rec_mount_ex(d, &v, 4, &mi) == -1);  /* only 4 kept */

    /* damage the newest root's table: mount falls back one commit */
    uint8_t junkblk[BLOCK_SIZE];
    memset(junkblk, 0x5A, sizeof junkblk);
    disk_write(d, SLOT_BASE + 2 * sb.roots[0].slot, junkblk);
    CHECK(rec_mount_ex(d, &v, 0, &mi) == 0);
    CHECK(mi.root_used == 1 && mi.roots_skipped == 1 && read_eq(&v->live, "f", "gen3"));
    CowTree t;
    CHECK(ckpt_read(v, "c3", &t) == 0);        /* that commit's checkpoints too */

    /* keep working from there: new commit is newest, older roots stay usable */
    fs_write(v, "f", "after fallback", 14);
    rec_commit(v);
    CHECK(v->generation == 5);
    vol_free(v);
    CHECK(rec_read_super(d, &sb) == 0 && sb.roots[0].generation == 5);
    CHECK(rec_mount(d, &v) == 0 && read_eq(&v->live, "f", "after fallback"));
    CHECK(vol_check(v) == 0);
    vol_free(v);
    CHECK(rec_mount_ex(d, &v, 2, &mi) == 0 && read_eq(&v->live, "f", "gen3"));
    vol_free(v);

    /* many commits: always at most 4 roots, slots recycled, all mountable */
    CHECK(rec_mount(d, &v) == 0);
    char txt[16];
    for (int i = 0; i < 12; i++) {
        snprintf(txt, sizeof txt, "loop%d", i);
        fs_write(v, "f", txt, (uint32_t)strlen(txt));
        rec_commit(v);
    }
    vol_free(v);
    for (int back = 0; back < 4; back++) {
        snprintf(txt, sizeof txt, "loop%d", 11 - back);
        CHECK(rec_mount_ex(d, &v, back, &mi) == 0 && read_eq(&v->live, "f", txt));
        CHECK(vol_check(v) == 0);
        vol_free(v);
    }
    disk_destroy(d);
}

static void test_double_crash(void)
{
    puts("recovery: two crashes in a row during superblock writes");
    for (int first = 0; first < 2; first++) {        /* which copy the 1st crash tears */
        Disk *inner = ramdisk_create(), *d = faultdisk_create(inner);
        Volume *v = rec_format(d);
        fs_write(v, "f", "one", 3);
        rec_commit(v);
        /* commit writes: root table, refcounts, primary, mirror (= 0..3) */
        fs_write(v, "f", "two", 3);                  /* data writes come first */
        fs_write(v, "g", "x", 1);
        /* crash 1: tear the primary (first=0) or the mirror (first=1) */
        long target = first == 0 ? 2 : 3;
        faultdisk_arm(d, target, 1);
        rec_commit(v);
        vol_free(v);
        faultdisk_arm(d, -1, 0);
        MountInfo mi;
        CHECK(rec_mount_ex(d, &v, 0, &mi) >= 0);
        CHECK(mi.sb_repaired == 1);                  /* the bad copy was rewritten */
        CHECK(read_eq(&v->live, "f", first == 0 ? "one" : "two"));
        /* crash 2: tear the OTHER copy during the next commit */
        fs_write(v, "f", "three", 5);
        faultdisk_arm(d, first == 0 ? 3 : 2, 1);
        rec_commit(v);
        vol_free(v);
        faultdisk_arm(d, -1, 0);
        int r = rec_mount_ex(d, &v, 0, &mi);
        CHECK(r >= 0);                               /* still mountable */
        if (r >= 0) { CHECK(vol_check(v) == 0); vol_free(v); }
        disk_destroy(d);
        disk_destroy(inner);
    }
}

int main(void)
{
    test_files();
    test_posix();
    test_checkpoints();
    test_checkpoint_kinds();
    test_manual_ckpt();
    test_auto_ckpt();
    test_prepost_ckpt();
    test_rollback_n_mixed();
    test_ckpt_persistence();
    test_duplication();
    test_recovery();
    test_orphans();
    test_backup_roots();
    test_double_crash();
    if (failures) { printf("%d check(s) FAILED\n", failures); return 1; }
    puts("all tests passed");
    return 0;
}
