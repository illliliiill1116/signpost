/*
 * entry.h -- the 8-byte table entry shared by the table-based hint models.
 *
 *     bits  0..IDX-1        leaf   node number of the leaf that contains the bucket's first key (0 = none)
 *     bits  IDX..2*IDX-1    next   node number of the first leaf that starts inside the bucket (0 = none)
 *     bits  2*IDX..63       q      where `next` starts inside the bucket, in units of 2^qshift, rounded UP
 *                                  (0 = no next); HENT_Q_SUB marks a pointer to a sub-table instead
 *
 * IDX = SP_ARENA_BITS (node numbers, mem.h). Pick: a key goes to `next` when
 * (key - s) >> qshift >= q; rounding q up makes that imply key >= next.lo, so the
 * pick never names a leaf above the key. Either pick satisfies the valid-start
 * lemma (hint.h).
 *
 * Sub-table pointer: q == HENT_Q_SUB and bits 0..43 hold address >> 6 (tables are 64-byte aligned).
 */
#ifndef SP_HINT_ENTRY_H
#define SP_HINT_ENTRY_H

#include <stdint.h>
#include "base/config.h"

#define HENT_IDX_BITS SP_ARENA_BITS
#define HENT_Q_BITS   (64 - 2 * HENT_IDX_BITS)
#define HENT_Q_SUB    (((uint64_t)1 << HENT_Q_BITS) - 1)

_Static_assert(HENT_Q_BITS >= 8 && HENT_Q_BITS <= 32,
               "hint entry: SP_ARENA_BITS must be in 16..28 so that an entry holds two node numbers and a position");

static inline unsigned hent_qshift(unsigned shift) { return shift > HENT_Q_BITS ? shift - HENT_Q_BITS : 0; }

static inline uint32_t hent_e_leaf(uint64_t e) { return (uint32_t)(e & (((uint64_t)1 << HENT_IDX_BITS) - 1)); }
static inline uint32_t hent_e_next(uint64_t e) { return (uint32_t)((e >> HENT_IDX_BITS) & (((uint64_t)1 << HENT_IDX_BITS) - 1)); }
static inline uint64_t hent_e_q(uint64_t e)    { return e >> (2 * HENT_IDX_BITS); }

/*
 * Entry for the bucket starting at s (width 2^shift): `leaf` holds s; `next`, if
 * non-zero, starts at projected key nf and is recorded only if nf lies inside the bucket.
 */
static inline uint64_t hent_make(uint64_t s, unsigned shift, uint32_t leaf, uint32_t next, uint64_t nf)
{
    uint64_t q = 0;
    if (!ZLOC_ON(NEXT)) next = 0;                            /* (ablation: an entry names one leaf) */
    if (next && nf > s) {
        uint64_t d = nf - s, qs = hent_qshift(shift);
        if (d < ((uint64_t)1 << shift)) {
            q = (d + (((uint64_t)1 << qs) - 1)) >> qs;              /* round up */
            if (q >= HENT_Q_SUB) q = 0;
        }
    }
    if (!q) next = 0;
    return (uint64_t)leaf | (uint64_t)next << HENT_IDX_BITS | q << (2 * HENT_IDX_BITS);
}

/* node number chosen for projected key kp inside the bucket starting at s */
static inline uint32_t hent_pick(uint64_t s, unsigned shift, uint64_t e, uint64_t kp)
{
    uint64_t q = hent_e_q(e);
    return q && ((kp - s) >> hent_qshift(shift)) >= q ? hent_e_next(e) : hent_e_leaf(e);
}


/* ---- pointer to a sub-table ---- */

#define HENT_ADDR_BITS 44

static inline int hent_is_sub(uint64_t e) { return hent_e_q(e) == HENT_Q_SUB; }

/* the table must be 64-byte aligned and its address must fit: returns 0 if it does not */
static inline int hent_make_sub(const void *tab, uint64_t *out)
{
    uintptr_t a = (uintptr_t)tab;
    if ((a & 63) || (a >> 6) >= ((uint64_t)1 << HENT_ADDR_BITS)) return 0;
    *out = (uint64_t)(a >> 6) | (HENT_Q_SUB << (2 * HENT_IDX_BITS));
    return 1;
}

static inline void *hent_sub_ptr(uint64_t e) { return (void *)(uintptr_t)((e & (((uint64_t)1 << HENT_ADDR_BITS) - 1)) << 6); }

#endif
