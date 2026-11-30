/* allocator.h - free space + a reference count per block
 *
 * refs[b] = # refs to the block b
 * committed[b] = refs[b] as of the last commit 
 *
 */
#ifndef ALLOCATOR_H
#define ALLOCATOR_H

#include <stdint.h>

#define ALLOC_HISTORY 4   // commits whose blocks are protected (backup roots)

typedef struct Allocator Allocator;   // this is how you "opaque" a a struct

Allocator *alloc_create(uint32_t nblocks, uint32_t first_usable);
void       alloc_destroy(Allocator *a);

uint32_t alloc_block(Allocator *a);              
void     alloc_ref(Allocator *a, uint32_t b);    
uint32_t alloc_unref(Allocator *a, uint32_t b);  
uint32_t alloc_refs(const Allocator *a, uint32_t b);
int      alloc_is_committed(const Allocator *a, uint32_t b);

// History of protected commits, newest first. It must line up position by
// position with the superblock's list of backup roots: each commit adds
// the new one at the front and drops the last, exactly like the superblock.
void     alloc_commit(Allocator *a);                  // remember refs as the newest commit
void     alloc_protect(Allocator *a, const uint32_t *t); // append the next listed commit's
                                                         // table (NULL: damaged, keep its place)
const uint32_t *alloc_table(const Allocator *a);      // refs[], for saving 
void     alloc_load(Allocator *a, const uint32_t *t); // refs = t, history emptied
uint32_t alloc_used(const Allocator *a);              // blocks not free 
uint32_t alloc_nblocks(const Allocator *a);
uint32_t alloc_first(const Allocator *a);

#endif
