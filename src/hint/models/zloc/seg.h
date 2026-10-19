/*
 * seg.h -- a segment: where a bucket's leaves start at projections the tables cannot tell apart (many leaves
 * with one start: the pages of one site, titles that begin alike), the bucket's entry points to one of these
 * instead of a sub-table. It finds the leaf by comparing the key's bytes, not by arithmetic on a projection.
 *
 *     bucket [start, end)      |  L0  |  L1  |  L2  |  L3  | ...  |  Ln  |  next leaf (past end)
 *     route keys                 r0     r1     r2     r3            rn     bound
 *                                r0 = the smallest key of the bucket (the lens' key of `start`): every key
 *                                     the bucket gets is >= it; L0 is the leaf that holds start
 *                                ri = Li's lo for i >= 1 (a copy: the segment owns its bytes)
 *
 *     level 1 (root)   [ h(r0) h(r12) h(r24) ... ]              one node of up to 16 entries per node
 *                         |
 *     level 0          [ h(r0) ... h(r11) . . . . ] [ h(r12) ... ] ...   bottom nodes: 16 slots, 12 used
 *                       slot: head, leaf, route key                     when built, 4 left for splits
 *
 * A node holds the 8 bytes of its entries' route keys from the node's prefix length pfx: the common prefix of
 * its first route key and the next node's (the last node: `bound`, the lo of the leaf after the bucket; none at
 * the end of the tree). Every key that reaches the node lies between those two, so it shares the prefix, and
 * the heads order the entries. The 16 heads of a node are compared with the key's at once (two cache lines read
 * side by side, not a chain of probes); an equal head is decided on the route key's bytes (ties: rare, out of
 * line). Entry e of level k >= 1 is node e of level k - 1, so children are implicit: a node of level k, entry i,
 * leads to node node * 16 + i below. Its route key is that of the bottom slot (node * 16 + i) << (4 * k).
 *
 * The landing picks the last entry whose route key is <= the key: a leaf whose lo is <= the key (every slot's
 * leaf starts at or below its route key), so a valid start; staleness (a split since) costs steps right, never
 * a wrong result. Readers take no lock: a writer (events.c: a split inserting a slot in a bottom node) makes
 * `version` odd while it moves slots, and a landing that saw it odd, or changed, gives no candidate.
 */
#ifndef SP_HINT_ZLOC_SEG_H
#define SP_HINT_ZLOC_SEG_H

#include "hint/types.h"

#define ZLOC_SEG_F      16          /* entries a node */
#define ZLOC_SEG_FILL   12          /* slots of a bottom node filled when built */
#define ZLOC_SEG_LEVELS 8

typedef struct zloc_seg {
    uint32_t  version;              /* seqlock: odd while a writer moves bottom slots */
    uint32_t  lock;                 /* writers' try-lock (events hold the tree's locks: they never wait) */
    uint32_t  stale;                /* a change it could not take (a full node): feedback fits the bucket again */
    uint16_t  levels;               /* level 0: the bottom nodes; level levels - 1: one node */
    uint16_t  unused;
    uint32_t  nodes[ZLOC_SEG_LEVELS];       /* nodes on level k */
    uint32_t  first_node[ZLOC_SEG_LEVELS];  /* where level k's nodes start in heads[] and pfx[] */
    uint32_t  slots;                /* bottom slots: nodes[0] * ZLOC_SEG_F */
    uint32_t  arena_used, arena_cap;        /* route-key bytes */
    uint64_t  bytes;                /* the whole allocation (stats) */
    uint64_t (*heads)[ZLOC_SEG_F];  /* per node, 64-byte aligned */
    uint16_t *pfx;                  /* per node */
    uint8_t  *count;                /* per bottom node: slots in use */
    uint32_t *leaf;                 /* per bottom slot: node number */
    uint32_t *key_off;              /* per bottom slot: its route key in arena (read on ties only) */
    uint8_t  *key_len;
    uint8_t  *arena;
} zloc_seg_t;

/* the route key of bottom slot `slot` (its bytes are written before the slot is: acquire) */
static inline sp_key_t zloc_seg_key(const zloc_seg_t *seg, uint32_t slot)
{
    uint32_t off = SP_RD_ACQ(seg->key_off[slot]);
    return sp_key_from_bytes(seg->arena + off, SP_RD(seg->key_len[slot]));
}

/* the route key of entry e of level k: that of its first bottom slot, e << 4k */
static inline sp_key_t zloc_seg_entry_key(const zloc_seg_t *seg, unsigned k, uint64_t e)
{
    return zloc_seg_key(seg, (uint32_t)(e << (4 * k)));
}
_Static_assert(ZLOC_SEG_F == 16, "zloc_seg_entry_key: entry e of level k is bottom slot e << 4k");

/* entries in use in node `node` of level k: a bottom node's count; above, the nodes below it (at most ZLOC_SEG_F) */
static inline uint32_t zloc_seg_used(const zloc_seg_t *seg, unsigned k, uint64_t node)
{
    if (!k) return SP_RD(seg->count[node]);
    uint32_t below = seg->nodes[k - 1] - (uint32_t)node * ZLOC_SEG_F;
    return below < ZLOC_SEG_F ? below : ZLOC_SEG_F;
}

/* the leaf for key (any node is a valid start, NULL: none), reading the segment only */
node_t *zloc_seg_land(const zloc_seg_t *seg, sp_key_t key);

#endif
