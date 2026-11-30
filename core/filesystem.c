#include "filesystem.h"
#include "duplication.h"
#include <string.h>

static FdTable g_fdt; // global fd table
extern const FileOps btrfs_fops;

page_t fs_file_page(uint32_t inode_slot, uint32_t k) {
    return (DATA_PAGE + inode_slot * PAGEPERFILE + k);
}
#define file_page fs_file_page

void fs_load_inodes(const CowTree *t, InodeTable *it) {
    uint8_t buf[BLOCK_SIZE] = {0};
    vol_read_page(t, INODE_PAGE, buf);
    memcpy(it, buf, sizeof(*it));
}

void fs_load_dentries(const CowTree *t, DentryTable *dt) {
    uint8_t buf[BLOCK_SIZE] = {0};
    vol_read_page(t, DENTRY_PAGE, buf);
    memcpy(dt, buf, sizeof(*dt));
}

static void load_inodes(Volume *v, InodeTable *it) { fs_load_inodes(&v->live, it); }

static void save_inodes(Volume *v, const InodeTable *it) {
    uint8_t buf[BLOCK_SIZE] = {0};
    memcpy(buf, it, sizeof(*it));
    vol_write_page(v, INODE_PAGE, buf);
}

static void load_dentries(Volume *v, DentryTable *dt) { fs_load_dentries(&v->live, dt); }

// clear a file page; skip pages that are already empty so we don't build
// tree nodes just to store a 0
static void clear_page(Volume *v, page_t page) {
    if (cowtree_get(&v->live, page)) cowtree_set(&v->live, page, 0);
}

static void save_dentries(Volume *v, const DentryTable *dt) {
    uint8_t buf[BLOCK_SIZE] = {0};
    memcpy(buf, dt, sizeof(*dt));
    vol_write_page(v, DENTRY_PAGE, buf);
}

static int dentry_find(const DentryTable *dt, const char *name) {
    for (int i = 0; i < MAXDENTRIES; i++) {
        if (!dt->entries[i].used) continue;
        if (!strcmp(dt->entries[i].name, name)) return i;
    }
    return -1;
}

static int dentry_alloc(const DentryTable *dt) {
    for (int i = 0; i < MAXDENTRIES; i++) {
        if (dt->entries[i].used == 0) return i;
    }
    return -1;
}

static int inode_alloc(const InodeTable *it) {
    for (int i = 0; i < MAXFILES; i++) {
        if (it->entries[i].type == INODE_FREE) return i;
    }
    return -1;
}

// a volume is going away (unmount or crash): its descriptors die with it
static void forget_volume(Volume *v) {
    for (int i = 0; i < MAXOPENFILES; i++)
        if (g_fdt.slots[i].used && g_fdt.slots[i].vol == v)
            memset(&g_fdt.slots[i], 0, sizeof(g_fdt.slots[i]));
}

static int fd_alloc(void) {
    vol_on_free = forget_volume;
    for (int i = 0; i < MAXOPENFILES; i++) {
        if (g_fdt.slots[i].used == 0) return i;
    }
    return -1;
}

// how many descriptors have this inode open
static int open_count(Volume *v, uint32_t inoslot) {
    int n = 0;
    for (int i = 0; i < MAXOPENFILES; i++)
        if (g_fdt.slots[i].used && g_fdt.slots[i].vol == v && g_fdt.slots[i].inode_slot == inoslot) n++;
    return n;
}

// free an inode's data pages and the inode itself (it.entries is saved by the caller)
static void inode_free(Volume *v, InodeTable *it, uint32_t inoslot) {
    for (int k = 0; k < PAGEPERFILE; k++)
        clear_page(v, file_page(inoslot, k));
    memset(&it->entries[inoslot], 0, sizeof(it->entries[inoslot]));  // type = INODE_FREE
}

int fs_orphan_count(const CowTree *t) {
    InodeTable it;
    fs_load_inodes(t, &it);
    int n = 0;
    for (int i = 0; i < MAXFILES; i++) n += it.entries[i].type == INODE_ORPHAN;
    return n;
}

int fs_orphan_cleanup(Volume *v) {
    InodeTable it;
    load_inodes(v, &it);
    int freed = 0;
    for (uint32_t i = 0; i < MAXFILES; i++) {
        if (it.entries[i].type == INODE_ORPHAN && open_count(v, i) == 0) {
            inode_free(v, &it, i);
            freed++;
        }
    }
    if (freed) save_inodes(v, &it);
    return freed;
}

static FsFile *fd_get(int fd) {
    if (fd < 0 || fd >= MAXOPENFILES || !g_fdt.slots[fd].used) return NULL;
    return &g_fdt.slots[fd];
}

int bfopen(Volume *v, const char *name, int flags) {
    if (!v || !name || name[0] == '\0' || strlen(name) >= NAMELEN) return -1;

    InodeTable it;
    DentryTable dt;
    load_inodes(v, &it);
    load_dentries(v, &dt);

    int idx = dentry_find(&dt, name);
    int inoslot;

    if (idx < 0) {
        if (!(flags & BF_O_CREAT)) return -1;
        inoslot = inode_alloc(&it);
        int dslot = dentry_alloc(&dt);
        if (inoslot == -1 || dslot == -1) return -1;

        it.entries[inoslot].ino = FIRSTINO + inoslot;
        it.entries[inoslot].type = INODE_FILE;
        it.entries[inoslot].size = 0;
        it.entries[inoslot].nlink = 1;
        it.entries[inoslot].mode = 0644;

        dt.entries[dslot].used = 1;
        dt.entries[dslot].inode_slot = inoslot;
        strncpy(dt.entries[dslot].name, name, NAMELEN - 1);
        dt.entries[dslot].name[NAMELEN - 1] = '\0';

        save_inodes(v, &it);
        save_dentries(v, &dt);
    } else {
        inoslot = dt.entries[idx].inode_slot;
        if (flags & BF_O_TRUNC) {
            it.entries[inoslot].size = 0;
            for (int k = 0; k < PAGEPERFILE; k++)
                clear_page(v, file_page(inoslot, k));
            save_inodes(v, &it);
        }
    }

    int fd = fd_alloc();
    if (fd < 0) return -1;

    g_fdt.slots[fd].used = 1;
    g_fdt.slots[fd].vol = v;
    g_fdt.slots[fd].inode_slot = inoslot;
    g_fdt.slots[fd].flags = flags;
    g_fdt.slots[fd].offset = (flags & BF_O_APPEND) ? it.entries[inoslot].size : 0;
    g_fdt.slots[fd].fops = &btrfs_fops;

    return fd;
}

int bfcreat(Volume *v, const char *name, uint32_t mode) {
    (void)mode;
    return bfopen(v, name, BF_O_WRONLY | BF_O_CREAT | BF_O_TRUNC);
}

int32_t bflseek(int fd, int32_t offset, int whence) {
    FsFile *f = fd_get(fd);
    if (!f) return -1;

    int64_t new_off = 0;
    switch (whence) {
        case BF_SEEK_SET:
            new_off = offset;
            break;
        case BF_SEEK_CUR:
            new_off = (int64_t)f->offset + offset;
            break;
        case BF_SEEK_END: {
            InodeTable it;
            load_inodes(f->vol, &it);
            new_off = (int64_t)it.entries[f->inode_slot].size + offset;
            break;
        }
        default:
            return -1;
    }

    if (new_off < 0 || new_off > MAXFILESIZE) return -1;
    f->offset = (uint32_t)new_off;
    return (int32_t)new_off;
}

int bfclose(int fd) {
    FsFile *f = fd_get(fd);
    if (!f) return -1;

    Volume *v = f->vol;
    uint32_t inoslot = f->inode_slot;
    memset(f, 0, sizeof(*f));

    // last close of an unlinked (orphan) file: now its data can go
    InodeTable it;
    load_inodes(v, &it);
    if (it.entries[inoslot].type == INODE_ORPHAN && open_count(v, inoslot) == 0) {
        inode_free(v, &it, inoslot);
        save_inodes(v, &it);
    }
    return 0;
}

ssize_t bfread(int fd, void *buf, size_t count) {
    FsFile *f = fd_get(fd);
    if(!f) return -1;
    if(!(f->flags & BF_O_RDONLY)) return -1;
    if(count == 0) return 0;
    if(!buf) return -1;

    InodeTable it;
    load_inodes(f->vol, &it);
    uint32_t size = it.entries[f->inode_slot].size;
    if(f->offset >= size) return 0;

    uint32_t avail = size - f->offset;
    if(count > avail) count = avail; // clamping count to how much is available

    uint8_t *out = (uint8_t *)buf;
    size_t done = 0;
    uint8_t pagebuf[BLOCK_SIZE];

    while(done < count) {
        uint32_t k = f->offset / BLOCK_SIZE;
        uint32_t page_off = f->offset % BLOCK_SIZE;
        size_t chunk = BLOCK_SIZE - page_off;
        if(chunk > count - done) chunk = count - done; // clamping the chunk size
        vol_read_page(&f->vol->live,  file_page(f->inode_slot, k), pagebuf);
        memcpy(out + done, pagebuf + page_off, chunk); // copy a chunk that you just read into out
        done += chunk;
        f->offset += (uint32_t)chunk;
    }

    return (ssize_t)done;
}

ssize_t bfwrite(int fd, const void *buf, size_t count) {
    FsFile *f = fd_get(fd);
    if(!f) return -1;
    if(!(f->flags & BF_O_WRONLY)) return -1;
    if(count == 0) return 0;
    if(!buf) return -1;
    InodeTable it;
    load_inodes(f->vol, &it);
    Inode *ino = &it.entries[f->inode_slot];
    if(f->flags & BF_O_APPEND) {
        f->offset = ino->size; // jump to current EOF when appending
    }
    if(f->offset >= MAXFILESIZE) return -1; // cant write; file full

    uint32_t space = MAXFILESIZE - f->offset;
    if(count > space) count = space;

    const uint8_t *in = (const uint8_t *)buf;
    size_t done = 0;
    uint8_t pagebuf[BLOCK_SIZE];
    while(done < count) {
        uint32_t k = f->offset / BLOCK_SIZE;
        uint32_t page_off = f->offset % BLOCK_SIZE;
        size_t chunk = BLOCK_SIZE - page_off;
        if(chunk > count - done) chunk = count - done; // clamping the chunk size
        // read pagebuf just so that the partial page doesnt wipe out untouched bytes
        vol_read_page(&f->vol->live, file_page(f->inode_slot, k), pagebuf);
        if(memcmp(pagebuf + page_off, in + done, chunk) != 0 ||
           !cowtree_get(&f->vol->live, file_page(f->inode_slot, k))) {
            memcpy(pagebuf + page_off, in + done, chunk);
            // now write the the page into the location (copy-on-write: new block)
            vol_write_page(f->vol, file_page(f->inode_slot, k), pagebuf);
        }

        f->offset += (uint32_t)chunk;
        done += chunk;
    }

    if(f->offset > ino->size) {
        ino->size = f->offset;
        save_inodes(f->vol, &it); 
    }

    return (ssize_t)done;
}

int bfunlink(Volume *v, const char *name) {
    if(!v || !name || name[0] == '\0') return -1;

    DentryTable dt;
    InodeTable it;
    load_dentries(v, &dt);
    load_inodes(v, &it);

    int idx = dentry_find(&dt, name);
    if(idx < 0) return -1;

    uint32_t inoslot = dt.entries[idx].inode_slot;

    // remove the dentry
    memset(&dt.entries[idx], 0, sizeof(dt.entries[idx]));
    save_dentries(v, &dt);

    // drop link count; only nuke data blocks if nobody points to this inode anymore
    if(it.entries[inoslot].nlink > 0) {
        it.entries[inoslot].nlink--;
    }

    if(it.entries[inoslot].nlink == 0) {
        if(open_count(v, inoslot) > 0) {
            // still open: keep inode + data as an orphan until the last close
            it.entries[inoslot].type = INODE_ORPHAN;
        } else {
            // zeroes everything, which also sets type = INODE_FREE (0)
            inode_free(v, &it, inoslot);
        }
    }

    save_inodes(v, &it);
    return 0;
}

int bfrename(Volume *v, const char *oldname, const char *newname) {
    if(!v || !oldname || !newname) return -1;
    if(oldname[0] == '\0' || newname[0] == '\0') return -1;
    if(strlen(newname) >= NAMELEN) return -1;

    DentryTable dt;
    load_dentries(v, &dt);

    int old_idx = dentry_find(&dt, oldname);
    if(old_idx < 0) return -1;

    // renaming an existing file to itself is a no-op
    if(!strcmp(oldname, newname)) return 0;

    // if newname already exists, unlink it first (posix rename overwrites)
    if(dentry_find(&dt, newname) >= 0) {
        bfunlink(v, newname);
        load_dentries(v, &dt); // reload after unlink modified page 1
        old_idx = dentry_find(&dt, oldname);
    }

    // inode stays untouched, we only swap the string in the dentry
    memset(dt.entries[old_idx].name, 0, NAMELEN);
    strncpy(dt.entries[old_idx].name, newname, NAMELEN - 1);
    dt.entries[old_idx].name[NAMELEN - 1] = '\0';

    save_dentries(v, &dt);
    return 0;
}

const FileOps btrfs_fops = {
    .open = bfopen,
    .creat = bfcreat,
    .read = bfread,
    .write = bfwrite,
    .lseek = bflseek,
    .rename = bfrename,
    .unlink = bfunlink,
    .close = bfclose
};