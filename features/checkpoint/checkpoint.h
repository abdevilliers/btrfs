/* checkpoint.h - read-only copies of the whole filesystem
 * (btrfs counterpart: read-only snapshots; the kinds follow snapper,
 *  the snapshot manager used with btrfs).
 *
 * A checkpoint is one root-table entry pointing at a tree root. Taking
 * one copies 0 blocks: the live root just gains a reference. Later writes
 * copy only the path they change (node_cow), so a checkpoint costs space
 * only for data that has since changed.
 *
 * Kinds of checkpoint
 *   MANUAL  named by the user:            ckpt_create(v, "before-exam")
 *   AUTO    taken automatically (on every commit, or every N writes),
 *           with retention: only the newest `keep` AUTO ones are kept
 *   PRE     taken just BEFORE a risky operation ...
 *   POST    ... and just AFTER it, linked to its PRE. The pair records
 *           exactly what the operation changed (ckpt_diff) and lets you
 *           undo it (ckpt_undo).
 *
 * Every kind is the same mechanism; they differ in who creates them,
 * how they are named and when they are deleted.
 *
 * Rolling back: checkpoints are ordered by age, newest = "1 back".
 * ckpt_rollback_back(v, N, ...) jumps to ANY earlier checkpoint, not just
 * the last one, and can keep the newer ones so you can roll forward again.
 */
#ifndef CHECKPOINT_H
#define CHECKPOINT_H

#include "volume.h"

typedef enum { CKPT_MANUAL = 0, CKPT_AUTO = 1, CKPT_PRE = 2, CKPT_POST = 3 } CkptKind;
const char *ckpt_kind_name(uint32_t kind);

/* --- creating: each returns the new checkpoint's id, or -1 --- */
int ckpt_create(Volume *v, const char *name);   /* MANUAL, unique name    */
int ckpt_auto(Volume *v, int keep);             /* AUTO "auto-<id>"; keep the
                                                   newest `keep` (0 = all) */
int ckpt_pre(Volume *v);                        /* PRE  "pre-<id>"        */
int ckpt_post(Volume *v, int pre_id);           /* POST "post-<id>"       */

/* --- finding and reading --- */
int ckpt_list(Volume *v, RootEntry out[MAX_CKPT]);   /* newest first */
const RootEntry *ckpt_find(Volume *v, const char *name_or_id); /* "c1" or "3" */
int ckpt_read(Volume *v, const char *name, CowTree *out);    /* for fs_read */

/* --- rolling back --- */
/* keep_newer = 1 keeps checkpoints newer than the target (roll forward
 * later); 0 deletes them. */
int ckpt_rollback(Volume *v, const char *name, int keep_newer);
int ckpt_rollback_back(Volume *v, int n_back, int keep_newer);   /* n >= 1 */
int ckpt_undo(Volume *v, int pre_id);   /* back to the PRE of a pre/post pair */

/* --- deleting --- */
int ckpt_delete(Volume *v, const char *name);
int ckpt_delete_kind(Volume *v, CkptKind kind);      /* returns how many */

/* --- comparing --- */
enum { CKPT_ADDED, CKPT_REMOVED, CKPT_MODIFIED };
typedef void (*ckpt_diff_fn)(const char *file, int change, void *ctx);
/* Files that differ between two checkpoints (to == NULL: the live fs).
 * Unchanged pages share blocks, so mostly block numbers are compared.
 * Returns the number of changed files, or -1. */
int ckpt_diff(Volume *v, const char *from, const char *to, ckpt_diff_fn fn, void *ctx);

#endif
