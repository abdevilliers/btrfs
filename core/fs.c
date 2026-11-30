#include "fs.h"
#include <string.h>

uint32_t fs_data_page(int slot, int k) { return fs_file_page((uint32_t)slot, (uint32_t)k); }

int fs_lookup(const CowTree *t, const char *name, FsEntry *out)
{
    DentryTable dt;
    fs_load_dentries(t, &dt);
    for (int i = 0; i < MAXDENTRIES; i++) {
        if (!dt.entries[i].used || strncmp(dt.entries[i].name, name, NAMELEN) != 0) continue;
        if (out) {
            InodeTable it;
            fs_load_inodes(t, &it);
            memset(out, 0, sizeof *out);
            memcpy(out->name, dt.entries[i].name, NAMELEN);
            out->slot = dt.entries[i].inode_slot;
            out->inode = it.entries[out->slot];
        }
        return (int)dt.entries[i].inode_slot;
    }
    return -1;
}

int fs_list(const CowTree *t, FsEntry out[MAXDENTRIES])
{
    DentryTable dt;
    InodeTable it;
    fs_load_dentries(t, &dt);
    fs_load_inodes(t, &it);
    int n = 0;
    for (int i = 0; i < MAXDENTRIES; i++) {
        if (!dt.entries[i].used) continue;
        memset(&out[n], 0, sizeof out[n]);
        memcpy(out[n].name, dt.entries[i].name, NAMELEN);
        out[n].slot = dt.entries[i].inode_slot;
        out[n].inode = it.entries[out[n].slot];
        n++;
    }
    return n;
}

long fs_read(const CowTree *t, const char *name, void *buf, uint32_t cap)
{
    FsEntry e;
    if (fs_lookup(t, name, &e) < 0) return -1;
    uint8_t page[BLOCK_SIZE];
    uint32_t done = 0, size = e.inode.size;
    for (uint32_t k = 0; done < size && done < cap; k++) {
        vol_read_page(t, fs_file_page(e.slot, k), page);
        uint32_t n = size - done;
        if (n > BLOCK_SIZE) n = BLOCK_SIZE;
        if (n > cap - done) n = cap - done;
        memcpy((uint8_t *)buf + done, page, n);
        done += n;
    }
    return (long)done;
}

int fs_create(Volume *v, const char *name)
{
    int fd = bfopen(v, name, BF_O_WRONLY | BF_O_CREAT);
    if (fd < 0) return -1;
    bfclose(fd);
    return fs_lookup(&v->live, name, NULL);
}

void fs_set_size(Volume *v, int slot, uint32_t size)
{
    InodeTable it;
    fs_load_inodes(&v->live, &it);
    if (it.entries[slot].size == size) return;
    it.entries[slot].size = size;
    uint8_t buf[BLOCK_SIZE] = {0};
    memcpy(buf, &it, sizeof it);
    vol_write_page(v, INODE_PAGE, buf);
}

int fs_write(Volume *v, const char *name, const void *data, uint32_t len)
{
    if (len > MAXFILESIZE) return -1;
    int slot = fs_create(v, name);
    if (slot < 0) return -1;

    int written = 0;
    uint8_t newp[BLOCK_SIZE], oldp[BLOCK_SIZE];
    for (int k = 0; k < PAGEPERFILE; k++) {
        uint32_t page = fs_data_page(slot, k);
        uint32_t off = (uint32_t)k * BLOCK_SIZE;
        uint32_t old = cowtree_get(&v->live, page);
        if (off < len) {
            uint32_t n = len - off < BLOCK_SIZE ? len - off : BLOCK_SIZE;
            memset(newp, 0, BLOCK_SIZE);
            memcpy(newp, (const uint8_t *)data + off, n);
            if (old) {
                disk_read(v->disk, old, oldp);
                if (memcmp(oldp, newp, BLOCK_SIZE) == 0) continue;  /* unchanged */
            }
            vol_write_page(v, page, newp);
            written++;
        } else if (old) {
            cowtree_set(&v->live, page, 0);   /* file got shorter */
        }
    }
    fs_set_size(v, slot, len);
    return written;
}

int fs_delete(Volume *v, const char *name) { return bfunlink(v, name); }
