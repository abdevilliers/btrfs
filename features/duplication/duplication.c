#include "duplication.h"
#include "filesystem.h"
#include <string.h>
static int find_slot(const DentryTable *dt, const char *name) {
    int i;
    for(i = 0; i < MAXDENTRIES; i++) {
        if(dt->entries[i].used && (strcmp(dt->entries[i].name, name) == 0)) return (int)dt->entries[i].inode_slot;
    }

    return -1;
}

int dup_copy_page(Volume *v, uint32_t from, uint32_t to) {
    if(from >= MAX_PAGES || to >= MAX_PAGES) return -1;
    uint32_t blk = cowtree_get(&v->live, from);
    if(blk == 0 && cowtree_get(&v->live, to) == 0) return 0;
    if(blk) alloc_ref(v->alloc, blk);
    cowtree_set(&v->live, to, blk);
    return 0;
}

int dup_copy_file(Volume *v, const char *src, const char *dst) {
    if(!v || !src || !dst || strcmp(src, dst) == 0) return -1;

    DentryTable dt;
    InodeTable it;

    fs_load_dentries(&v->live, &dt);
    int src_slot;
    if((src_slot = find_slot(&dt, src)) < 0) return -1;

    fs_load_inodes(&v->live, &it);
    uint32_t src_size = it.entries[src_slot].size;

    int dfd = bfcreat(v, dst, 0644); // mode is ignored?
    if(dfd < 0) return -1;
    bfclose(dfd);
    fs_load_dentries(&v->live, &dt); // stale df! found out the hard way 

    int dst_slot;
    if((dst_slot = find_slot(&dt, dst)) < 0) return -1;

    for(uint32_t k = 0; k < PAGEPERFILE; k++) {
        if(dup_copy_page(v, fs_file_page(src_slot, k), fs_file_page(dst_slot, k)) < 0) {
            return -1;
        }
    }

    fs_load_inodes(&v->live, &it);
    it.entries[dst_slot].size = src_size;
    uint8_t buf[BLOCK_SIZE] = {0};
    memcpy(buf, &it, sizeof it);
    vol_write_page(v, INODE_PAGE, buf);
    return 0;
}