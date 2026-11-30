/* fs.h - whole-file helpers on top of filesystem.h (the POSIX-style API).
 *
 * filesystem.h owns the on-disk layout of every tree:
 *   page 0                      inode table   (MAXFILES inodes)
 *   page 1                      dentry table  (name -> inode slot)
 *   page 2 + slot*16 + k        page k of the file in inode `slot`
 *
 * bfopen/bfread/bfwrite work through file descriptors on the LIVE tree.
 * The helpers here take a CowTree, so the same code reads the live
 * filesystem or any checkpoint (btrfs counterpart: DIR_ITEM -> INODE_ITEM
 * -> EXTENT_DATA lookups in an FS tree).
 */
#ifndef FS_H
#define FS_H

#include <stdint.h>
#include "filesystem.h"

#define MAX_FILES       MAXFILES
#define PAGES_PER_FILE  PAGEPERFILE
#define MAX_FILE_SIZE   MAXFILESIZE
#define NAME_LEN        NAMELEN

typedef struct {
    char     name[NAMELEN];
    uint32_t slot;          /* inode slot */
    Inode    inode;         /* ino, type, size, nlink, mode */
} FsEntry;

uint32_t fs_data_page(int slot, int k);

/* --- reading: any tree --- */
int  fs_lookup(const CowTree *t, const char *name, FsEntry *out); /* slot or -1 */
int  fs_list(const CowTree *t, FsEntry out[MAXDENTRIES]);         /* count */
long fs_read(const CowTree *t, const char *name, void *buf, uint32_t cap);

/* --- writing: the live tree --- */
/* Replace the whole file (created if needed). Pages whose contents did
 * not change are not rewritten. Returns pages written, or -1. */
int  fs_write(Volume *v, const char *name, const void *data, uint32_t len);
int  fs_delete(Volume *v, const char *name);                     /* bfunlink */

/* Used by duplication: get/create an inode slot, set a file's size. */
int  fs_create(Volume *v, const char *name);    /* slot or -1 */
void fs_set_size(Volume *v, int slot, uint32_t size);

#endif
