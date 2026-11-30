#ifndef FILESYSTEM_H_
#define FILESYSTEM_H_
/*
the filesystem
*/

// just gonna make it like posix

#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>
#include "cowtree.h"
#include "volume.h"

#define MAXFILES 15
#define MAXOPENFILES 32
#define MAXDENTRIES 32
#define PAGEPERFILE 16
#define MAXFILESIZE (PAGEPERFILE * BLOCK_SIZE)
#define NAMELEN 24 //24 char 
#define FIRSTINO 257 // the first inodes addr


#define BF_O_RDONLY 0x01
#define BF_O_WRONLY 0x02
#define BF_O_RDWR 0x03
#define BF_O_CREAT 0x04
#define BF_O_TRUNC 0x08
#define BF_O_APPEND 0x10

#define BF_SEEK_SET 0
#define BF_SEEK_CUR 1
#define BF_SEEK_END 2

#define INODE_PAGE 0
#define DENTRY_PAGE 1
#define DATA_PAGE 2 // data starts from here

typedef uint32_t inotype_t; // specify the type of inode
typedef uint32_t page_t; //page number

// INODE_ORPHAN: unlinked (no name, nlink 0) but still open. Its data is kept
// until the last close. Being in the inode table, the orphan mark is saved
// with each commit, so after a crash mount can free it (btrfs: ORPHAN items).
typedef enum { INODE_FREE, INODE_FILE, INODE_DIR, INODE_ORPHAN } InodeType;

typedef struct {
    uint32_t ino;
    inotype_t type; 
    uint32_t size;
    uint32_t nlink;
    uint32_t mode;
} Inode;

typedef struct {
    uint32_t used;
    uint32_t inode_slot;
    char name[NAMELEN];
} Dentry; // maps name -> inode slot

// dentry and inode table

typedef struct {Inode entries[MAXFILES];} InodeTable;
typedef struct {Dentry entries[MAXDENTRIES];} DentryTable;


// Fops

typedef struct FileOps FileOps;
typedef struct FsFile FsFile;

struct FileOps {
    int (*open)(Volume *v, const char *name, int flags);
    int (*creat)(Volume *v, const char *name, uint32_t mode);
    ssize_t (*read)(int fd, void *buf, size_t count);
    ssize_t (*write)(int fd, const void *buf, size_t count);
    int (*rename)(Volume *v, const char *oldname, const char *newname);
    int (*unlink)(Volume *v, const char *name);
    int32_t (*lseek)(int fd, int32_t offset, int whence);
    int (*close)(int fd);
};

struct FsFile {
    int used;
    Volume *vol; // the volume it belongs to
    uint32_t inode_slot; // where is its inode
    uint32_t offset;
    int flags; // access mode
    const FileOps *fops;
};

typedef struct {FsFile slots[MAXOPENFILES]; } FdTable;

// all posix functions to implement

int bfopen(Volume *v, const char *name, int flags);
ssize_t bfread(int fd, void *buf, size_t count);
ssize_t bfwrite(int fd, const void *buf, size_t count);
int bfrename(Volume *v, const char *oldname, const char *newname);
int bfunlink(Volume *v, const char *name);
int bfclose(int fd);
int32_t bflseek(int fd, int32_t offset, int whence);
int bfcreat(Volume *v, const char *name, uint32_t mode);

// layout helpers: work on ANY tree (live or checkpoint), used by fs.h,
// checkpoint and duplication
page_t fs_file_page(uint32_t inode_slot, uint32_t k);
void   fs_load_inodes(const CowTree *t, InodeTable *it);
void   fs_load_dentries(const CowTree *t, DentryTable *dt);

// orphans: free every orphan inode that no descriptor has open (called by
// mount after a crash, and after a rollback). Returns how many were freed.
int    fs_orphan_cleanup(Volume *v);
int    fs_orphan_count(const CowTree *t);



#endif
