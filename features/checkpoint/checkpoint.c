#include "checkpoint.h"
#include "fs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *ckpt_kind_name(uint32_t kind)
{
    static const char *names[] = { "manual", "auto", "pre", "post" };
    return kind < 4 ? names[kind] : "?";
}

static int find_name(Volume *v, const char *name)
{
    for (int i = 0; i < MAX_CKPT; i++)
        if (v->table[i].used && strncmp(v->table[i].name, name, CKPT_NAME) == 0)
            return i;
    return -1;
}

static int find_id(Volume *v, uint32_t id)
{
    for (int i = 0; i < MAX_CKPT; i++)
        if (v->table[i].used && v->table[i].id == id) return i;
    return -1;
}

const RootEntry *ckpt_find(Volume *v, const char *s)
{
    int i = find_name(v, s);
    if (i < 0) {
        char *end;
        unsigned long id = strtoul(s, &end, 10);
        if (*s && !*end) i = find_id(v, (uint32_t)id);
    }
    return i < 0 ? NULL : &v->table[i];
}

/* The one primitive every kind uses: a new entry sharing the live root. */
static int take(Volume *v, CkptKind kind, const char *name, uint32_t pair)
{
    for (int i = 0; i < MAX_CKPT; i++) {
        RootEntry *e = &v->table[i];
        if (e->used) continue;
        memset(e, 0, sizeof *e);
        e->used = 1;
        e->id = v->next_id++;
        e->kind = kind;
        e->pair = pair;
        e->root = v->live.root;
        e->generation = v->generation;
        if (name) strncpy(e->name, name, CKPT_NAME - 1);
        else      snprintf(e->name, CKPT_NAME, "%s-%u", ckpt_kind_name(kind), e->id);
        if (e->root) alloc_ref(v->alloc, e->root);    /* live root refs +1 */
        return (int)e->id;
    }
    return -1;                                         /* table full */
}

int ckpt_create(Volume *v, const char *name)
{
    if (!name || !name[0] || strlen(name) >= CKPT_NAME || ckpt_find(v, name)) return -1;
    if (strspn(name, "0123456789") == strlen(name)) return -1;  /* would look like an id */
    for (int k = 1; k < 4; k++) {                    /* reserved for generated names */
        size_t l = strlen(ckpt_kind_name((uint32_t)k));
        if (!strncmp(name, ckpt_kind_name((uint32_t)k), l) && name[l] == '-') return -1;
    }
    return take(v, CKPT_MANUAL, name, 0);
}

int ckpt_pre(Volume *v) { return take(v, CKPT_PRE, NULL, 0); }

int ckpt_post(Volume *v, int pre_id)
{
    int p = find_id(v, (uint32_t)pre_id);
    if (p < 0 || v->table[p].kind != CKPT_PRE || v->table[p].pair) return -1;
    int id = take(v, CKPT_POST, NULL, (uint32_t)pre_id);
    if (id > 0) v->table[p].pair = (uint32_t)id;
    return id;
}

static void drop_entry(Volume *v, int i)
{
    RootEntry *e = &v->table[i];
    if (e->pair) {                                    /* unlink the partner */
        int p = find_id(v, e->pair);
        if (p >= 0) v->table[p].pair = 0;
    }
    cowtree_drop(v->disk, v->alloc, e->root, DEPTH);  /* stops at shared blocks */
    memset(e, 0, sizeof *e);
}

int ckpt_delete(Volume *v, const char *name)
{
    const RootEntry *e = ckpt_find(v, name);
    if (!e) return -1;
    drop_entry(v, (int)(e - v->table));
    return 0;
}

int ckpt_delete_kind(Volume *v, CkptKind kind)
{
    int n = 0;
    for (int i = 0; i < MAX_CKPT; i++)
        if (v->table[i].used && v->table[i].kind == (uint32_t)kind) { drop_entry(v, i); n++; }
    return n;
}

int ckpt_list(Volume *v, RootEntry out[MAX_CKPT])
{
    int n = 0;
    for (int i = 0; i < MAX_CKPT; i++)
        if (v->table[i].used) out[n++] = v->table[i];
    for (int i = 1; i < n; i++) {                      /* newest first */
        RootEntry x = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].id < x.id) { out[j + 1] = out[j]; j--; }
        out[j + 1] = x;
    }
    return n;
}

int ckpt_auto(Volume *v, int keep)
{
    /* retention: drop the oldest AUTO checkpoints so that, with the new
     * one, at most `keep` remain; also make room if the table is full */
    for (;;) {
        RootEntry list[MAX_CKPT];
        int n = ckpt_list(v, list), autos = 0, oldest = -1;
        for (int i = 0; i < n; i++)
            if (list[i].kind == CKPT_AUTO) { autos++; oldest = i; }
        int full = n == MAX_CKPT;
        if (oldest < 0 || !((keep > 0 && autos >= keep) || full)) break;
        drop_entry(v, find_id(v, list[oldest].id));
    }
    return take(v, CKPT_AUTO, NULL, 0);
}

int ckpt_read(Volume *v, const char *name, CowTree *out)
{
    const RootEntry *e = ckpt_find(v, name);
    if (!e) return -1;
    *out = vol_tree(v, e->root);
    return 0;
}

static int rollback_slot(Volume *v, int slot, int keep_newer)
{
    uint32_t target = v->table[slot].root, id = v->table[slot].id;

    if (target) alloc_ref(v->alloc, target);              /* live gets a ref */
    cowtree_drop(v->disk, v->alloc, v->live.root, DEPTH); /* old live tree */
    v->live.root = target;
    fs_orphan_cleanup(v);           /* the restored tree may hold orphans
                                       whose descriptors are long gone */
    if (!keep_newer)
        for (int i = 0; i < MAX_CKPT; i++)
            if (v->table[i].used && v->table[i].id > id) drop_entry(v, i);
    return 0;
}

int ckpt_rollback(Volume *v, const char *name, int keep_newer)
{
    const RootEntry *e = ckpt_find(v, name);
    return e ? rollback_slot(v, (int)(e - v->table), keep_newer) : -1;
}

int ckpt_rollback_back(Volume *v, int n_back, int keep_newer)
{
    RootEntry list[MAX_CKPT];
    int n = ckpt_list(v, list);
    if (n_back < 1 || n_back > n) return -1;
    return rollback_slot(v, find_id(v, list[n_back - 1].id), keep_newer);
}

int ckpt_undo(Volume *v, int pre_id)
{
    int p = find_id(v, (uint32_t)pre_id);
    if (p < 0 || v->table[p].kind != CKPT_PRE) return -1;
    return rollback_slot(v, p, 1);
}

/* ---- diff ---- */
static int same_file(const CowTree *a, const FsEntry *fa, const CowTree *b, const FsEntry *fb)
{
    if (fa->inode.size != fb->inode.size) return 0;
    uint8_t pa[BLOCK_SIZE], pb[BLOCK_SIZE];
    for (int k = 0; k < PAGES_PER_FILE; k++) {
        uint32_t ba = cowtree_get(a, fs_data_page((int)fa->slot, k));
        uint32_t bb = cowtree_get(b, fs_data_page((int)fb->slot, k));
        if (ba == bb) continue;                        /* shared block: same data */
        vol_read_page(a, fs_data_page((int)fa->slot, k), pa);
        vol_read_page(b, fs_data_page((int)fb->slot, k), pb);
        if (memcmp(pa, pb, BLOCK_SIZE)) return 0;
    }
    return 1;
}

int ckpt_diff(Volume *v, const char *from, const char *to, ckpt_diff_fn fn, void *ctx)
{
    CowTree a, b;
    if (ckpt_read(v, from, &a)) return -1;
    if (to) { if (ckpt_read(v, to, &b)) return -1; }
    else    b = v->live;
    if (a.root == b.root) return 0;                    /* same tree */

    static FsEntry la[MAXDENTRIES], lb[MAXDENTRIES];
    int na = fs_list(&a, la), nb = fs_list(&b, lb), changes = 0;
    for (int i = 0; i < na; i++) {
        FsEntry e;
        if (fs_lookup(&b, la[i].name, &e) < 0) { fn(la[i].name, CKPT_REMOVED, ctx); changes++; }
        else if (!same_file(&a, &la[i], &b, &e)) { fn(la[i].name, CKPT_MODIFIED, ctx); changes++; }
    }
    for (int i = 0; i < nb; i++)
        if (fs_lookup(&a, lb[i].name, NULL) < 0) { fn(lb[i].name, CKPT_ADDED, ctx); changes++; }
    return changes;
}
