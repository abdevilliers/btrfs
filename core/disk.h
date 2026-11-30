/* disk.h - an abstract block device
 */
#ifndef DISK_H
#define DISK_H

#include <stdint.h>

#define BLOCK_SIZE 4096u   /* bytes per block */
#define NBLOCKS    1024u   /* blocks per disk -> a 4 MiB disk */

typedef struct Disk Disk;

typedef struct DiskOps {
    void (*read)(Disk *, uint32_t blk, void *buf);
    void (*write)(Disk *, uint32_t blk, const void *buf);
    void (*flush)(Disk *);
    void (*destroy)(Disk *);
} DiskOps;                       // ops struct for each disk

struct Disk {
    const DiskOps *ops;
    uint32_t nblocks;
    unsigned long reads, writes; // number of reads and writes per disk
};

void disk_read(Disk *d, uint32_t blk, void *buf);
void disk_write(Disk *d, uint32_t blk, const void *buf);
void disk_flush(Disk *d);
void disk_destroy(Disk *d);

Disk *ramdisk_create(void);                          // create a "disk" in memory
Disk *filedisk_open(const char *path, int *existed); // disk stored in a file, survives restarts

/* Fault-injection disk for crash testing. It wraps another disk and passes
 * everything through until it is "armed": after `after_writes` more writes
 * it loses power - that write and every later one never reach the inner
 * disk (the program keeps running on a private copy until it returns).
 * With torn = 1 the fatal write is torn: only its first FAULT_TORN_BYTES
 * bytes are new, the rest of the block keeps its old contents (64 bytes
 * cuts the superblock in the middle of its root list).
 * destroy() frees only the wrapper, not the inner disk. */
#define FAULT_TORN_BYTES 64
Disk *faultdisk_create(Disk *inner);
void  faultdisk_arm(Disk *d, long after_writes, int torn);
long  faultdisk_writes(Disk *d);   /* writes passed through since arming */
int   faultdisk_dead(Disk *d);

#endif
