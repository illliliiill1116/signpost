/*
 * chaos.h -- a hostile model for testing. Proposes whatever it can think
 * of: nothing, a random node from the arena (leaf of any tree, internal node,
 * dead or recycled node), the leaf it last saw for this key, that leaf's right
 * neighbour, an internal node of this tree it once saw for some key hashing
 * alike (a level-L start that is often right, sometimes above the key or too
 * far left). The whole test suite must pass under it, which shows that
 * correctness does not depend on the model.
 *
 * It keeps counters of the outcomes it was told about, so tests can check that
 * every rejection path was actually taken.
 */
#ifndef SP_HINT_CHAOS_H
#define SP_HINT_CHAOS_H

#include "mem/mem.h"
#include "hint/types.h"

#define HINT_WANTS_FEEDBACK_chaos 1
#define HINT_WANTS_EVENTS_chaos   1
#define HINT_HAS_STATS_chaos      0

#define CHAOS_SLOTS 256

typedef struct {
    node_t  *slot[CHAOS_SLOTS];      /* last covering leaf seen for keys hashing here */
    node_t  *after[CHAOS_SLOTS];     /* its right neighbour at the time */
    node_t  *upper[CHAOS_SLOTS];     /* an internal node that covered such a key once */
    uint64_t outcomes[5];            /* indexed by SP_OBS_*; atomic adds */
    uint64_t landed_up;              /* HIT or WALKED from a candidate above the leaves */
    uint64_t splits, unlinks, shifts;
} hint_chaos_t;

static inline unsigned chaos_slot(sp_key_t key) { return (unsigned)(sp_key_hash(key) >> 56); }

static inline uint64_t chaos_rnd(void)
{
    static __thread uint64_t s;
    if (!s) s = (uint64_t)(uintptr_t)&s | 1;
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    return s;
}

static inline void hint_chaos_init(hint_chaos_t *h, struct sp *t) { (void)t; memset(h, 0, sizeof *h); }
static inline void hint_chaos_free(hint_chaos_t *h)               { (void)h; }

static inline node_t *hint_chaos_land(hint_chaos_t *h, sp_key_t key)
{
    uint64_t r = chaos_rnd();
    node_t *known = SP_RD(h->slot[chaos_slot(key)]);
    switch (r % 10) {
    case 0: case 1:
        return NULL;
    case 2: {                                        /* anything at all */
        mem_stats_t st;
        mem_stats(&st);
        return mem_node_at(chaos_rnd() % (st.carved ? st.carved : 1));
    }
    case 3:                                          /* the neighbour of what we knew */
        return SP_RD(h->after[chaos_slot(key)]);
    case 4: case 5:                                  /* higher up */
        return SP_RD(h->upper[chaos_slot(key)]);
    default:
        return known;
    }
}

static inline void hint_chaos_feedback(hint_chaos_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    __atomic_fetch_add(&h->outcomes[o->outcome], 1, __ATOMIC_RELAXED);
    if (o->level && (o->outcome == SP_OBS_HIT || o->outcome == SP_OBS_WALKED))
        __atomic_fetch_add(&h->landed_up, 1, __ATOMIC_RELAXED);
    if (o->leaf) {
        hint_node_t ln;
        SP_WR(h->slot[chaos_slot(key)], o->leaf);
        SP_WR(h->after[chaos_slot(key)], sp_node_read(t, o->leaf, &ln) ? ln.next : NULL);
    }
    uint64_t r = chaos_rnd();
    if (r % 8 == 0) {                                /* a slow path, now and then: the covering node a few levels up */
        node_t *up = sp_node_cover(t, key, 1 + (unsigned)(r >> 8) % 3);
        if (up) SP_WR(h->upper[chaos_slot(key)], up);
    }
}

static inline void hint_chaos_on_split(hint_chaos_t *h, const hint_split_t *ev)
{
    (void)ev;
    __atomic_fetch_add(&h->splits, 1, __ATOMIC_RELAXED);
}

static inline void hint_chaos_on_unlink(hint_chaos_t *h, const hint_unlink_t *ev)
{
    __atomic_fetch_add(&h->unlinks, 1, __ATOMIC_RELAXED);
    /* leave a pointer to the dead node behind on purpose */
    SP_WR(h->slot[chaos_slot(ev->dead_lo)], ev->dead);
}

static inline void hint_chaos_on_shift(hint_chaos_t *h, const hint_shift_t *ev)
{
    __atomic_fetch_add(&h->shifts, 1, __ATOMIC_RELAXED);
    /* a pointer to a leaf that now starts above the keys it is stored for, on purpose */
    SP_WR(h->slot[chaos_slot(ev->old_lo)], ev->leaf);
}

#endif
