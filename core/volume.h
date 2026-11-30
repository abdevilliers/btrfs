/* volume.h - the live tree + a root table of named trees*/

// good morning sir


 /**
 Disk layout 
 0 = boot block (not used)
 1 = superblock
 2 = superblock mirror
 3, 4  = slot 0: root table, refcount table
 5, 6  = slot 1
 7, 8  = slot 2
 9, 10 = slot 3
 11,12 = slot 4      (4 backup roots + 1 spare, so a commit never
                      overwrites the tables of a root the superblock lists)
 13 .. = tree nodes + data blocks; this is given as first to the allocator
  */
#ifndef VOLUME_H
#define VOLUME_H

#include <stdint.h>
#include "disk.h"
#include "allocator.h"
#include "cowtree.h"

#define SB_PRIMARY   1u
#define SB_MIRROR    2u
#define SLOT_BASE    3u          // slot s: table at 3+2s, refs at 4+2s 
#define NROOTS       4u          // backup roots kept (the last 4 commits)
#define NSLOTS       (NROOTS + 1u) // table slots: one per root + a spare
#define FIRST_FREE   (SLOT_BASE + 2u * NSLOTS)

#define MAX_CKPT     16
#define CKPT_NAME    32

// One entry per checkpoint. It holds one reference to its tree's root. 
typedef struct {
    uint32_t used;
    uint32_t id;           // creation order: 1, 2, 3 ...
    uint32_t root;         // root block
    uint32_t kind;         // manual / auto / pre / post (see checkpoint.h)
    uint64_t generation;   // commit number when it was taken
    uint32_t pair;         // pre <-> post partner id, 0 = none
    uint32_t pad;
    char     name[CKPT_NAME];
} RootEntry;

typedef struct {
    Disk      *disk;
    Allocator *alloc;
    CowTree    live;                 // the current btree in focus; you can write to the live tree
    RootEntry  table[MAX_CKPT];      // ckpt table
    uint32_t   next_id;
    uint64_t   generation;           // gen number
    uint32_t   sb_slot;              // variable used for slotting, could be restricted to 1 and 0, but this gives alignment
} Volume;

/**
Slotting:
the idea is to write the changes into a different slot as the one last written to
this kind of ping pong system allows you to have a recovery after a crash
 */

// Called by vol_free so upper layers can forget per-volume state (the file
// layer closes that volume's descriptors: after a crash nothing is open).
extern void (*vol_on_free)(Volume *v);

Volume *vol_create(Disk *d);      // empty volume in memory
void    vol_free(Volume *v);      /* forget the in-memory state*/

/* Page I/O on the live tree. Every write goes to a NEW data block. */
void vol_write_page(Volume *v, uint32_t page, const void *data);
void vol_read_page(const CowTree *t, uint32_t page, void *buf);

/* A read-only view of any tree root (live or checkpoint). */
CowTree vol_tree(Volume *v, uint32_t root);

// returns the number of blocks whose refcount is incorrect; 0 = healthy
// toy version of fsck 
int vol_check(Volume *v);

#endif
