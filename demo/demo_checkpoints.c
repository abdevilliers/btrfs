/* demo_checkpoints.c - one narrated demo per kind of checkpoint.
 *
 *   ./build/demo-checkpoints manual     MANUAL: named checkpoints, read old versions
 *   ./build/demo-checkpoints auto       AUTO: one per commit, retention keeps newest N
 *   ./build/demo-checkpoints prepost    PRE/POST: record an operation, diff it, undo it
 *   ./build/demo-checkpoints rollback   roll back N checkpoints (mixed kinds), and forward
 *   ./build/demo-checkpoints persist    every kind survives a crash + remount
 *   ./build/demo-checkpoints all        all of the above
 * Add --pause to wait for Enter between steps. */
#include <stdio.h>
#include <string.h>
#include "fs.h"
#include "checkpoint.h"
#include "recovery.h"

static int pause_mode;
static Disk *d;
static Volume *v;

static void step(const char *title)
{
    if (pause_mode) { printf("\n  [press Enter]"); fflush(stdout); getchar(); }
    printf("\n--- %s\n", title);
}

static void banner(const char *title)
{
    printf("\n==================================================\n %s\n==================================================\n", title);
}

static void fresh(void)
{
    if (v) vol_free(v);
    if (d) disk_destroy(d);
    d = ramdisk_create();
    v = rec_format(d);
}

static void put(const char *name, const char *text)
{
    unsigned long c0 = cowtree_copies;
    fs_write(v, name, text, (uint32_t)strlen(text));
    printf("  write %-9s \"%s\"   (%lu tree nodes copied)\n", name, text, cowtree_copies - c0);
}

static void show(const CowTree *t, const char *label)
{
    FsEntry l[MAXDENTRIES];
    int n = fs_list(t, l);
    printf("  %s:", label);
    if (!n) printf(" (empty)");
    putchar('\n');
    for (int i = 0; i < n; i++) {
        char buf[48] = {0};
        fs_read(t, l[i].name, buf, sizeof buf - 1);
        printf("      %-9s \"%s\"\n", l[i].name, buf);
    }
}

static void list(void)
{
    RootEntry l[MAX_CKPT];
    int n = ckpt_list(v, l);
    printf("  checkpoints (newest first):\n      back  id  kind    name        pair\n");
    if (!n) puts("      (none)");
    for (int i = 0; i < n; i++) {
        printf("      %4d  %2u  %-6s  %-10s", i + 1, l[i].id, ckpt_kind_name(l[i].kind), l[i].name);
        if (l[i].pair) printf("  %s %u", l[i].kind == CKPT_PRE ? "-> post" : "<- pre", l[i].pair);
        putchar('\n');
    }
}

static void check(void)
{
    printf("  vol_check() = %d (%s)\n", vol_check(v), vol_check(v) ? "BROKEN" : "every refcount correct");
}

static void print_change(const char *file, int change, void *ctx)
{
    (void)ctx;
    static const char *what[] = { "+ added   ", "- removed ", "~ modified" };
    printf("      %s %s\n", what[change], file);
}

static const char *ids(int id) { static char b[12]; snprintf(b, sizeof b, "%d", id); return b; }

/* ------------------------------------------------------------------ */

static void demo_manual(void)
{
    banner("MANUAL checkpoints: named by you");
    fresh();
    step("write a file and take a checkpoint called 'draft'");
    put("essay.txt", "first draft");
    uint32_t used = alloc_used(v->alloc);
    ckpt_create(v, "draft");
    printf("  checkpoint 'draft' taken: blocks in use %u -> %u (nothing copied)\n", used, alloc_used(v->alloc));

    step("keep editing; take another checkpoint 'final'");
    put("essay.txt", "polished final version");
    put("refs.txt", "bibliography");
    ckpt_create(v, "final");
    list();

    step("mess up the live filesystem");
    fs_delete(v, "refs.txt");
    put("essay.txt", "oops, overwritten");
    show(&v->live, "live");

    step("checkpoints are read-only copies: read old versions without rolling back");
    CowTree t;
    ckpt_read(v, "draft", &t); show(&t, "inside 'draft'");
    ckpt_read(v, "final", &t); show(&t, "inside 'final'");

    step("roll back to 'final'");
    ckpt_rollback(v, "final", 1);
    show(&v->live, "live");
    check();
}

static void demo_auto(void)
{
    banner("AUTO checkpoints: one per commit, keep the newest 3");
    fresh();
    ckpt_create(v, "baseline");
    puts("  (a manual 'baseline' checkpoint, to show auto cleanup never touches it)");
    char text[16];
    for (int i = 1; i <= 6; i++) {
        snprintf(text, sizeof text, "save #%d", i);
        step(text);
        put("game.sav", text);
        int id = ckpt_auto(v, 3);
        rec_commit(v);
        printf("  commit -> AUTO checkpoint %d (generation %llu)\n", id, (unsigned long long)v->generation);
        list();
    }
    step("only the newest 3 AUTO checkpoints remain; their contents:");
    RootEntry l[MAX_CKPT];
    int n = ckpt_list(v, l);
    for (int i = 0; i < n; i++) {
        CowTree t = vol_tree(v, l[i].root);
        char buf[32] = {0};
        if (fs_read(&t, "game.sav", buf, sizeof buf - 1) < 0)
            printf("      %-10s game.sav did not exist yet\n", l[i].name);
        else
            printf("      %-10s game.sav = \"%s\"\n", l[i].name, buf);
    }
    check();
}

static void demo_prepost(void)
{
    banner("PRE/POST checkpoints: record an operation, see it, undo it");
    fresh();
    put("config", "port=80");
    put("app.log", "started");
    put("cache", "tmp data");

    step("take a PRE checkpoint before a risky 'upgrade'");
    int pre = ckpt_pre(v);
    printf("  PRE checkpoint %d\n", pre);

    step("the upgrade changes several files");
    put("config", "port=8080 tls=on");
    put("migrate.sql", "ALTER TABLE ...");
    fs_delete(v, "cache");
    puts("  delete cache");
    show(&v->live, "live");

    step("take the POST checkpoint, linked to the PRE");
    int post = ckpt_post(v, pre);
    printf("  POST checkpoint %d\n", post);
    list();

    step("diff PRE -> POST: exactly what the upgrade did");
    char p[12];
    strcpy(p, ids(pre));
    ckpt_diff(v, p, ids(post), print_change, NULL);

    step("the upgrade was bad: undo it (back to the PRE checkpoint)");
    ckpt_undo(v, pre);
    show(&v->live, "live");

    step("changed our mind: redo = roll back to the POST checkpoint");
    ckpt_rollback(v, ids(post), 1);
    show(&v->live, "live");
    check();
}

static void demo_rollback(void)
{
    banner("ROLLBACK N checkpoints back (any kind, not just the last)");
    fresh();
    put("notes", "v1");  ckpt_create(v, "start");
    put("notes", "v2");  ckpt_auto(v, 0);
    put("notes", "v3");  int pre = ckpt_pre(v);
    put("notes", "v4");  ckpt_post(v, pre);
    put("notes", "v5");  ckpt_create(v, "latest");
    put("notes", "v6 (live, not checkpointed)");
    list();

    int order[] = { 3, 5, 1, 2 };
    char t[48];
    for (int i = 0; i < 4; i++) {
        snprintf(t, sizeof t, "rollback %d back", order[i]);
        step(t);
        ckpt_rollback_back(v, order[i], 1);
        show(&v->live, "live");
    }
    step("rollback 4 back AND delete the newer checkpoints");
    ckpt_rollback_back(v, 4, 0);
    show(&v->live, "live");
    list();
    check();
}

static void demo_persist(void)
{
    banner("PERSISTENCE: all kinds survive a crash");
    fresh();
    put("f", "committed");
    ckpt_create(v, "manual-one");
    ckpt_auto(v, 2);
    int pre = ckpt_pre(v);
    put("f", "after op");
    ckpt_post(v, pre);
    rec_commit(v);
    printf("  commit (generation %llu)\n", (unsigned long long)v->generation);
    list();

    step("after the commit: add a checkpoint, delete one, change a file ... then crash");
    ckpt_create(v, "not-saved");
    ckpt_delete(v, "manual-one");
    put("f", "never committed");
    list();
    vol_free(v);
    puts("  *** crash: in-memory state lost ***");

    step("mount again");
    int which = rec_mount(d, &v);
    printf("  mounted generation %llu from the %s superblock\n",
           (unsigned long long)v->generation, which == 0 ? "primary" : "mirror");
    list();
    show(&v->live, "live");
    check();
}

int main(int argc, char **argv)
{
    const char *what = "all";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--pause")) pause_mode = 1;
        else what = argv[i];
    }
    int all = !strcmp(what, "all"), ran = 0;
    if (all || !strcmp(what, "manual"))   { demo_manual();   ran++; }
    if (all || !strcmp(what, "auto"))     { demo_auto();     ran++; }
    if (all || !strcmp(what, "prepost"))  { demo_prepost();  ran++; }
    if (all || !strcmp(what, "rollback")) { demo_rollback(); ran++; }
    if (all || !strcmp(what, "persist"))  { demo_persist();  ran++; }
    if (!ran) {
        puts("usage: demo-checkpoints [manual|auto|prepost|rollback|persist|all] [--pause]");
        return 1;
    }
    vol_free(v);
    disk_destroy(d);
    return 0;
}
