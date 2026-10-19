/*
 * entry.h -- the 8-byte table entry of zloc's tables (hint/models/zloc/).
 *
 * A table cuts the projected key space into buckets of 2^shift keys. Each bucket's entry is one word,
 * either a LEAF PAIR or a pointer to a SUB-TABLE:
 *
 *     leaf pair    63              2*IDX  2*IDX-1         IDX  IDX-1            0
 *                  +--------------------+--------------------+------------------+
 *                  |      next_at       |        next        |       leaf       |
 *                  +--------------------+--------------------+------------------+
 *
 *     sub-table    +--------------------+---------+----------------------------+
 *                  |   HENT_SUB_MARK    |    0    |   table address >> 6       |
 *                  +--------------------+---------+----------------------------+
 *     segment      |   HENT_SUB_MARK    |    1    |   segment address >> 6     |   (the 0/1: bit 44)
 *                  +--------------------+---------+----------------------------+
 *
 *   leaf     node number (mem.h) of the leaf that holds the bucket's first key (0: none)
 *   next     node number of the first leaf that starts inside the bucket (0: none)
 *   next_at  where `next` starts, counted from the bucket's start in units of 2^unit_shift, ROUNDED UP
 *            (0: no next); the all-ones value instead marks a sub-table pointer
 *
 * IDX = SP_ARENA_BITS. Which leaf a key gets:
 *
 *     bucket start                     next.lo
 *     |----------- leaf ----------------|----------- next --------------|
 *                                 ^ next_at, rounded up: never left of next.lo
 *
 * A key goes to `next` when its offset into the bucket, in units, is >= next_at. Rounding next_at up
 * makes that imply key >= next.lo, so the pick never names a leaf that starts above the key: either
 * answer is a valid start (the valid-start lemma, hint.h). That needs next_lo (and a leaf's start in
 * general) to be a projection at and above which every key is >= the leaf's lo: lo's own projection
 * only if it is all of lo; for a longer lo, one more (zloc/tab.h, zloc_start).
 */
#ifndef SP_HINT_ENTRY_H
#define SP_HINT_ENTRY_H

#include <stdint.h>
#include "base/config.h"

#define HENT_IDX_BITS  SP_ARENA_BITS
#define HENT_POS_BITS  (64 - 2 * HENT_IDX_BITS)              /* bits of next_at */
#define HENT_SUB_MARK  (((uint64_t)1 << HENT_POS_BITS) - 1)  /* next_at of a sub-table pointer */
#define HENT_IDX_MASK  (((uint64_t)1 << HENT_IDX_BITS) - 1)

_Static_assert(HENT_POS_BITS >= 8 && HENT_POS_BITS <= 32,
               "hint entry: SP_ARENA_BITS must be in 16..28 so that an entry holds two node numbers and a position");

/* the unit of next_at in a bucket of 2^shift keys: a bucket wider than next_at can count is counted coarser */
static inline unsigned hent_unit_shift(unsigned shift) { return shift > HENT_POS_BITS ? shift - HENT_POS_BITS : 0; }

static inline uint32_t hent_leaf(uint64_t entry)    { return (uint32_t)(entry & HENT_IDX_MASK); }
static inline uint32_t hent_next(uint64_t entry)    { return (uint32_t)((entry >> HENT_IDX_BITS) & HENT_IDX_MASK); }
static inline uint64_t hent_next_at(uint64_t entry) { return entry >> (2 * HENT_IDX_BITS); }

/*
 * The leaf-pair entry of the bucket [bucket_start, bucket_start + 2^shift): `leaf` holds bucket_start;
 * `next`, starting at projected key next_lo, is kept only if it starts strictly inside the bucket.
 */
static inline uint64_t hent_make(uint64_t bucket_start, unsigned shift, uint32_t leaf, uint32_t next, uint64_t next_lo)
{
    uint64_t next_at = 0;
    if (!ZLOC_ON(NEXT)) next = 0;                            /* (ablation: an entry names one leaf) */
    if (next && next_lo > bucket_start) {
        uint64_t offset = next_lo - bucket_start;
        unsigned unit   = hent_unit_shift(shift);
        if (offset < ((uint64_t)1 << shift)) {               /* inside the bucket */
            next_at = (offset + (((uint64_t)1 << unit) - 1)) >> unit;   /* in units, rounded up */
            if (next_at >= HENT_SUB_MARK) next_at = 0;       /* would read as a sub-table pointer: drop next */
        }
    }
    if (!next_at) next = 0;
    return (uint64_t)leaf | (uint64_t)next << HENT_IDX_BITS | next_at << (2 * HENT_IDX_BITS);
}

/* the node number a leaf-pair entry gives a key `units` past its bucket's start (units of 2^hent_unit_shift) */
static inline uint32_t hent_pick(uint64_t entry, uint64_t units)
{
    uint64_t next_at = hent_next_at(entry);
    return next_at && units >= next_at ? hent_next(entry) : hent_leaf(entry);
}


/* ---- pointer to a sub-table or a segment ---- */

/*
 * Both are pointers: hent_is_sub holds for either, so everything that must not overwrite a pointer (a leaf
 * pair's rewrite, a repair) leaves both alone. A segment (zloc/seg.h) is told apart by bit HENT_ADDR_BITS,
 * which no table address reaches; what goes down into the pointer asks hent_is_seg first.
 */
#define HENT_ADDR_BITS 44                                    /* address >> 6: tables are 64-byte aligned */
#define HENT_SEG_BIT   ((uint64_t)1 << HENT_ADDR_BITS)

_Static_assert(HENT_ADDR_BITS < 2 * HENT_IDX_BITS, "hint entry: the segment bit must lie below next_at");

static inline int hent_is_sub(uint64_t entry) { return hent_next_at(entry) == HENT_SUB_MARK; }
static inline int hent_is_seg(uint64_t entry) { return hent_is_sub(entry) && (entry & HENT_SEG_BIT); }

/* the entry pointing to `p`, a table (seg 0) or a segment, in *out; 0 if it cannot be one (not 64-byte aligned, or too high) */
static inline int hent_make_ptr(const void *p, int seg, uint64_t *out)
{
    uintptr_t addr = (uintptr_t)p;
    if ((addr & 63) || (addr >> 6) >= ((uint64_t)1 << HENT_ADDR_BITS)) return 0;
    *out = (uint64_t)(addr >> 6) | (seg ? HENT_SEG_BIT : 0) | (HENT_SUB_MARK << (2 * HENT_IDX_BITS));
    return 1;
}
static inline int hent_make_sub(const void *tab, uint64_t *out) { return hent_make_ptr(tab, 0, out); }

static inline void *hent_sub_ptr(uint64_t entry) { return (void *)(uintptr_t)((entry & (HENT_SEG_BIT - 1)) << 6); }

#endif
