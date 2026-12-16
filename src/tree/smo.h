/*
 * smo.h -- changes to the tree's structure: a split (split.c), a full leaf handing entries to a neighbour
 * (shift.c), an unlink (del.c). Private to src/tree/.
 *
 * Each locks every node it changes with the version the descent read, all or nothing (lock_path,
 * lock_nodes): a failed upgrade gives back what it took and waits for the one that was held, so writers
 * never wait on each other while holding a lock.
 */
#ifndef SP_TREE_SMO_H
#define SP_TREE_SMO_H

#include "tree/tree.h"

/* lock path[top..0] with their versions, top down: all of them (1), or none (0, having waited for the one that was taken) */
static inline int lock_path(node_t **path, const uint64_t *versions, int top)
{
    int level = top;
    while (level >= 0 && vl_upgrade(&path[level]->ctrl, versions[level])) level--;
    if (level < 0) {
        node_leaf_quiesce(path[0]);                       /* an update in progress finishes first (node/layout.h) */
        return 1;
    }
    for (int i = top; i > level; i--) vl_abort(&path[i]->ctrl, versions[i]);   /* unchanged: give them back as they were */
    vl_wait(&path[level]->ctrl);
    return 0;
}

/* lock locks[0..count) with the versions seen[], in that order: all (1) or none (0, having waited for the one that was taken) */
_Static_assert(offsetof(node_t, ctrl) == 0, "lock_nodes: a lock is its node");
static inline int lock_nodes(vlock_t **locks, const uint64_t *seen, int count)
{
    int locked = 0;
    while (locked < count && vl_upgrade(locks[locked], seen[locked])) locked++;
    if (locked == count) {
        for (int i = 0; i < count; i++) node_leaf_quiesce((node_t *)locks[i]);   /* ctrl is a node's first field */
        return 1;
    }
    for (int i = 0; i < locked; i++) vl_abort(locks[i], seen[i]);
    vl_wait(locks[locked]);
    return 0;
}

static inline void unlock_nodes(vlock_t **locks, int count)
{
    for (int i = 0; i < count; i++) vl_unlock(locks[i]);
}

/*
 * The separator of a leaf split at mid: the shortest string above the left half's last key and no greater
 * than the right half's first (the first key cut after the first byte where they differ: docs/leaf.md P1),
 * so that it usually fits in a head and needs no copy. Trees of 8-byte keys take the first key as it is.
 *
 *     left half's last   "apple-pie"
 *     right half's first "apricot"         separator "apr": > "apple-pie", <= "apricot"
 */
static inline sp_key_t leaf_separator(sp_t *t, node_t *n, uint32_t mid)
{
    const slot_t *vals = node_vals(n, t->kf);
    if (!t->kf) return node_leaf_key(NULL, node_heads(n)[mid], vals[mid].val);
    sp_key_t last_left = node_record_key_(t->kf, vals[mid - 1].val), first_right = node_record_key_(t->kf, vals[mid].val);
    return sp_key_prefix(first_right, sp_key_cpl(last_left, first_right) + 1);
}

/* new nodes for a split, allocated and locked before any tree lock is taken; a retry keeps them (split.c) */
typedef struct {
    node_t  *n[SP_MAX_HEIGHT + 1];
    unsigned count, used;
} pool_t;

/* the nodes a split did not take go back, unpublished */
void pool_release(pool_t *pool);

/*
 * The full leaf path[0] splits, and the levels above it as far as they are full (split.c). path, versions
 * and height are the descent's; the new nodes come from pool. 1 done, 0 something changed (descend again).
 */
int put_split(sp_t *t, sp_key_t key, uint64_t val, node_t **path, uint64_t *versions, unsigned height, pool_t *pool);

/*
 * The full leaf path[0] hands entries to a neighbour under its parent path[1] instead (shift.c). 1 moved
 * (descend again: there is room now), 0 no neighbour has room (split), -1 something changed (descend again).
 */
int leaf_shift(sp_t *t, node_t **path, uint64_t *versions);

/*
 * Locked leaves leaf and nb, neighbours, leaf settled: leaf's entries [first, first + moved) go to nb, on
 * the side `right` of leaf, whose range will reach up to (right: down to) sep (shift.c). The fences are
 * the caller's to move.
 */
void shift_entries(sp_t *t, node_t *leaf, node_t *nb, int right, uint32_t first, uint32_t moved, sp_key_t sep);

#endif
