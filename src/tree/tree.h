/*
 * tree.h -- the index: SP levels of linked nodes, level 0 = leaves.
 *
 * Shape invariants (checked by sp_check, see check.c):
 *   - every level is a chain of nodes whose fences tile [SP_KEY_MIN, SP_KEY_MAX);
 *   - head[l] is the first node of level l (lo == SP_KEY_MIN);
 *   - an internal entry (k, child) has k == child->lo, and the entries of level
 *     l+1, read left to right, list exactly the nodes of level l, left to right;
 *   - the top level (head[height-1]) is a single node: the root. It is a leaf
 *     while height == 1. When the root splits, a new level is created at once.
 *
 * Growth. head[l] is written once, before `height` is raised past l, and never
 * changes afterwards. `height` is published with a release store and read with
 * an acquire load, so a reader that sees height == h also sees head[0..h-1]:
 * that pair is the tree's whole "view". A reader holding an old (smaller)
 * height is fine: it starts lower and walks right, which only costs hops.
 * `height` changes only while the writer holds the lock of the old root.
 */
/*
 * Concurrency model (the contract every later layer relies on; implemented in
 * walk.h, smo.h, get.c, put.c, split.c, shift.c, del.c, scan.c):
 *
 *  - Readers take no locks and write nothing. They walk down with version
 *    validation (descend), read a leaf optimistically, and validate it.
 *  - A put first tries the FAST PATH: upgrade the leaf's lock with the version
 *    the descent read (one CAS; if anything changed, the CAS fails and we
 *    retry) and write its entry after the leaf's last (node.h, a leaf's tail).
 *    No search is repeated under the lock, and none is made for the key's place.
 *  - Whoever needs a leaf's keys in order settles it first (node_leaf_settle),
 *    under its lock: a split, a move to a neighbour, and a scan. A scan is a
 *    reader in every other way; it takes that one lock by upgrading the version
 *    it read the leaf under, so it never waits while holding a lock either.
 *  - If the leaf is full, the SPLIT PATH decides, from the versions already
 *    read, exactly which nodes the split will touch: levels 0..W-1 split and
 *    level W (the lowest ancestor with room) absorbs the last separator. It
 *    locks all of them by upgrading their read versions, top down, all or
 *    nothing: a failed upgrade releases everything and retries, so writers
 *    never wait on each other while holding a lock (no deadlock, no lock
 *    order to get wrong). The split then runs to completion under those locks,
 *    so the tree is structurally consistent whenever a lock is released.
 *  - Before a full leaf splits, it gives entries to a neighbour under the same
 *    parent with room (shift.c): the same all-or-nothing upgrade
 *    takes the leaf, the neighbour and the parent; the boundary between the
 *    two leaves moves, in both fences and in the parent's separator. No node
 *    appears or goes, so separators above the parent are untouched.
 *  - If every ancestor is full (W == height) the root splits and a new root
 *    level is created. That is decided under the old root's lock and
 *    re-checked against `height` once it is held.
 *  - A delete removes the entry from its leaf under the leaf's lock. If that
 *    leaves the leaf empty or sparse, a descent follows and the leaf is
 *    unlinked (del.c): its entries go to its left neighbour on the leaf
 *    level, which takes its range (hi, next), and the leaf is marked
 *    SP_LEVEL_DEAD. The neighbour may be under another parent: then the
 *    boundary between the two subtrees moves up, from the leaf's lo to its
 *    hi, on every level up to their common ancestor, whose separator moves
 *    with it; a node above the leaf that loses its last child is unlinked
 *    the same way. One all-or-nothing upgrade takes every node that changes:
 *    the leaf and its ancestors up to that common ancestor, and the node left
 *    of each. The first node of each level (head) is never unlinked.
 *  - A node's lo moves (a shift, an unlink) only while its parent and its left
 *    neighbour are locked too, so a descent or a step right that validates
 *    them reaches a node that starts at or below the key.
 *  - A reader cannot land on an unlinked node through a validated pointer: the
 *    pointer lives in a node (parent or left neighbour) that is locked, hence
 *    version-bumped, by the same unlink. Stale holders fail their validation.
 *  - Every public operation runs between ebr_enter and ebr_exit (mem.h). An
 *    unlinked node is handed to node_retire and goes back to the arena only
 *    after every operation that could have seen it has finished. Node memory is
 *    type-stable and versions never restart, so even a pointer that outlives
 *    its epoch reads nodes, never garbage pages.
 */
#ifndef SP_TREE_H
#define SP_TREE_H

#include "signpost.h"
#include "node/node.h"
#include "mem/mem.h"
#include "hint/hint.h"
#include "tree/keys.h"

/*
 * The operations on internal keys (key.h); the public API (signpost.h) builds keys and calls these.
 * sp_scan_key writes values, and, if keys is not NULL, each entry's head (the key, in a tree of 8-byte keys).
 */
int    sp_get_key(sp_t *t, sp_key_t key, uint64_t *val);
int    sp_put_key(sp_t *t, sp_key_t key, uint64_t val, uint64_t *old);
int    sp_del_key(sp_t *t, sp_key_t key, uint64_t *old);
size_t sp_scan_key(sp_t *t, sp_key_t from, uint64_t *vals, uint64_t *keys, size_t max);

/* operation types, for the landing meter */
enum { SP_OP_GET, SP_OP_PUT, SP_OP_DEL, SP_OP_N };

#if SP_FEAT_METER
typedef struct {
    uint64_t outcome[SP_OP_N][5];                    /* by SP_OBS_* */
    uint64_t hops[SP_OP_N][SP_HINT_MAX_HOPS + 1];    /* SP_OBS_WALKED only: how many steps right */
    uint64_t loads[SP_OP_N];                         /* model loads, see HINT_COUNT_LOAD */
    uint64_t levels[SP_OP_N];                        /* HIT / WALKED only: sum of the candidates' levels (steps down) */
    uint64_t up[SP_OP_N];                            /* HIT / WALKED from a candidate above the leaves */
    uint64_t up_hit[SP_OP_N];                        /* of those, HIT (no step right) */
    uint64_t up_near[SP_OP_N];                       /* of those, HIT or one step right */
} sp_meter_t;
#endif

struct sp {
    unsigned height;                 /* number of levels, >= 1; SP_RD_ACQ / SP_WR_REL */
    node_t  *head[SP_MAX_HEIGHT];
    uint16_t id;                     /* stamped into node->owner; no other live tree has it (tree.c) */
    sp_kfn_t kfs;                    /* key_of, and its context */
    const sp_kfn_t *kf;              /* &kfs, or NULL: 8-byte keys only (node.h) */
    size_t   unlinked;               /* leaves unlinked so far (statistics); atomic add */
    size_t   unlinked_inner;         /* internal nodes unlinked with them (statistics); atomic add */
    size_t   shifted;                /* full leaves that gave entries to a neighbour instead of splitting (statistics); atomic add */
    sp_hint_t hint;
#if SP_FEAT_METER
    sp_meter_t meter;
#endif
};

/* a key the public API is given (signpost.h): 1..SP_KEY_MAX_LEN bytes at a pointer a key can hold, 8 bytes without key_of */
static inline int key_arg_ok(const sp_t *t, const void *key, size_t len)
{
    return len >= 1 && len <= SP_KEY_MAX_LEN && sp_key_ptr_ok(key) && (t->kf || len == 8);
}

/* check.c: verify every structural invariant; returns 0 or -1 with a message in err */
typedef struct {
    unsigned height;
    size_t   nodes[SP_MAX_HEIGHT];   /* per level */
    size_t   keys;                   /* entries in the leaves */
    size_t   unlinked;               /* leaves unlinked since the tree was created */
    size_t   unlinked_inner;         /* internal nodes unlinked since the tree was created */
    size_t   shifted;                /* full leaves that gave entries to a neighbour (shift.c) */
} sp_stats_t;
int sp_check(sp_t *t, sp_stats_t *st, char *err, size_t errlen);

#endif
