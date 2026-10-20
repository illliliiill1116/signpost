/*
 * zloc.h -- zoom with local and relayed maintenance: a hierarchy of tables fitted to the leaves (lookups are
 * zoom's), but no change is ever made in one go: a region that has gone bad is refitted on its own, and
 * what is big is done a little per operation (a relay).
 *
 * The flat direct-mapped table (dmap) cuts the key space into equal buckets, which is right only when keys
 * are spread evenly: where they clump, one bucket spans dozens of leaves and the lookup walks or gives up.
 * zloc keeps the idea (one subtraction and one shift find the bucket) and fixes the geometry:
 *
 *     projected keys   0 ......................................................................... 2^64
 *     leaves              |L1  |L2 |L3     |L4|L5|L6|L7|L8|L9|                |L10      |L11   |
 *
 *     top table        [ b0     | b1     | b2     | b3     | b4     | b5     | b6     | b7     ]
 *                        L1|L2    L3       *        L9       L9       L9       L10      L11
 *                                          |
 *                                          v  b2 holds 6 leaf starts (>= SP_ZLOC_T): a table of its own,
 *     sub-table                   [ below | c0 | c1 | c2 | c3 ]   fitted to those starts, L4..L9,
 *                                   L3      L4|L5 L6|L7 L8   L9   not to the bucket
 *
 *   - a table covers [base, base + nbuckets * 2^shift) and holds one entry per bucket (entry.h):
 *     a leaf pair (the leaf that holds the bucket's start, and the leaf that starts inside it, if any:
 *     "L1|L2"), or a pointer to a sub-table;
 *   - a bucket in which SP_ZLOC_T or more leaves start gets a sub-table instead, whose range is fitted to
 *     exactly those leaf starts (first to last), not to the parent bucket. The landing goes straight to
 *     the cluster instead of halving its way there, so even a dense block in an otherwise empty half of
 *     the key space is two levels down;
 *   - a sub-table has a `below` entry for the keys of the parent bucket below its base (they belong to the
 *     leaf the bucket started in); keys above its last bucket take that last bucket. The top table has
 *     neither: outside its range there is no candidate;
 *   - a bucket whose leaves start at one projection (no table can tell them apart: the pages of one site,
 *     titles that begin alike) gets a segment instead (seg.h): a small directory of its leaves that compares
 *     the key's bytes against copies of their lo, and lands on the leaf. Keys of 8 bytes never make one (their
 *     starts are all distinct).
 *
 * Every entry only ever needs to name a leaf whose lo <= the bucket's start, so the hierarchy, like any
 * table model, can be stale or wrong without affecting results (valid-start lemma, hint.h).
 *
 * Keeping it up to date (only ever affects speed). Small changes are local and immediate, big ones are
 * relayed: sampled operations each do a small share (SP_ZLOC_RELAY_STEP units, about a microsecond), the
 * last one publishes the result with one CAS, and until then readers use what is there. The only build in
 * one go is the seed, at SP_ZLOC_MIN_LEAVES leaves (and hint_zloc_build, for tests). Entries made from what
 * a relay read earlier miss the splits and unlinks that came later: they are hints, and repair takes them up.
 *
 *     what happens                    who reacts                     where
 *     a leaf splits / is unlinked     rewrite the entries it moved   events.c (under the tree's locks)
 *     a landing walked or failed      repair the entry               feedback.c
 *       ... in a crowded bucket       deepen: a table of its own     feedback.c -> fit.c
 *           ... not apart             deepen: a segment              feedback.c -> fit.c
 *       ... through a stale segment   fit its bucket again           feedback.c -> fit.c
 *       ... above a sub-table         refit the sub-table            feedback.c -> fit.c
 *       ... above the top table       copy relay: more buckets       feedback.c -> copy.c
 *       ... outside the lens          fit the whole tree again       feedback.c -> fit.c
 *     the tree has doubled            fit the whole tree again       events.c -> feedback.c (duty) -> fit.c
 *
 * Each of these mechanisms can be turned off to measure it (ZLOC_ON, base/config.h; make ablation).
 *
 * Names: z is the model's state (hint_zloc_t), t the tree; a projected key is a "proj".
 *
 * Files:
 *   entry.h     the 8-byte entry of a table: a leaf pair, or a pointer to a sub-table or a segment
 *   tab.h       a table, the lens (projections past a shared prefix), the landing: the read side
 *   relay.h     the state of a relay and of the tables it builds
 *   internal.h  what the files below share
 *   tab.c       freeing, retiring and sizing the hierarchy
 *   seg.h       a segment: a bucket's directory compared by key bytes, its landing
 *   seg.c       segments built from a bucket's fit, and the landing through one
 *   seg_edit.c  the changes events make to a segment: a slot inserted, slots redirected
 *   events.c    on_split / on_unlink / on_shift: under the tree's locks, a bounded rewrite of leaf-pair entries
 *               and segment slots
 *   feedback.c  repair, deepen and refit from bad landings, sampling, and the duty of sampled operations
 *   fit.c       the fit relay: a table fitted to the leaves of a range (the whole tree, or one bucket)
 *   lens.c      the lens of a whole-tree fit, and keys made back from projections
 *   build.c     tables built from a list of fences, a bucket at a time (the fit relay's last phase)
 *   copy.c      the copy relay: a top table with more buckets when keys arrive above it
 */
#ifndef SP_HINT_ZLOC_H
#define SP_HINT_ZLOC_H

#include <stdlib.h>
#include <string.h>
#include "mem/mem.h"
#include "hint/models/zloc/relay.h"

#define HINT_WANTS_FEEDBACK_zloc 1
#define HINT_WANTS_EVENTS_zloc   1
#define HINT_HAS_STATS_zloc      1

typedef struct {
    zloc_tab_t *top;            /* the top table; NULL until the seed; release store / acquire load */
    uint32_t    duty;           /* something to do for sampled operations (seed, relay): read by every feedback */
    uint32_t    want_whole;     /* a whole-tree fit is wanted (on_split): the seed, or the tree has doubled since the last */
    uint32_t    frozen;         /* tests: no repairs and no relays, so on_split / on_unlink can be judged alone */
    char        pad[SP_CACHE_LINE - sizeof(void *) - 12];
    uint32_t    building;       /* single flight; a line of its own: trying it must not take the line land() reads */
    char        pad2[SP_CACHE_LINE - 4];
    uint64_t    leaves;         /* leaves in the tree, kept by on_split / on_unlink */
    uint64_t    built_leaves;   /* leaves when the top table was last fitted */
    uint64_t    rebuilds;       /* statistics: builds in one go (the seed) */
    uint64_t    repairs;        /* entries repaired */
    uint64_t    deepened;       /* tables grown by feedback */
    uint64_t    segments;       /* segments published (fit.c, publish_segment) */
    uint64_t    refits, relays;
    uint64_t    rng;            /* sampling (shared, racy: only its spread matters) */
    zloc_relay_t relay;
} hint_zloc_t;

static inline void hint_zloc_init(hint_zloc_t *z, struct sp *t)
{
    (void)t;
    memset(z, 0, sizeof *z);
    z->leaves = 1;
}

void hint_zloc_free_tree(void *top);           /* a table and every sub-table below it */
void hint_zloc_relay_abandon(hint_zloc_t *z);  /* drop a relay in progress (no concurrent operations, or z->building) */

/* no concurrent operations */
static inline void hint_zloc_free(hint_zloc_t *z)
{
    hint_zloc_relay_abandon(z);
    hint_zloc_free_tree(z->top);
    z->top = NULL;
}

static inline node_t *hint_zloc_land(hint_zloc_t *z, sp_key_t key)
{
    const zloc_tab_t *top = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    if (!top) return NULL;
    HINT_COUNT_LOAD();                                      /* table header and entry share cache lines */
    HINT_TOUCH(top);
    if (__builtin_expect(top->lens_off != 0, 0)) return zloc_land_through_lens_(top, key);
    return zloc_land_at(top, sp_key_proj(key), key);
}

void hint_zloc_stats(hint_zloc_t *z, hint_stats_t *st);   /* walks the hierarchy for its size: not for hot paths */

void hint_zloc_on_split(hint_zloc_t *z, const hint_split_t *ev);
void hint_zloc_on_unlink(hint_zloc_t *z, const hint_unlink_t *ev);
void hint_zloc_on_shift(hint_zloc_t *z, const hint_shift_t *ev);
void hint_zloc_feedback_slow(hint_zloc_t *z, struct sp *t, sp_key_t key, const hint_obs_t *obs);

/* the observation by value: nothing of the caller's obs escapes, so it never has to be in memory */
static __attribute__((noinline)) void hint_zloc_feedback_by_(hint_zloc_t *z, struct sp *t, sp_key_t key, node_t *leaf,
                                                             uint8_t outcome, uint8_t hops, uint8_t level, uint8_t loads)
{
    hint_obs_t obs = {.leaf = leaf, .outcome = outcome, .hops = hops, .level = level, .loads = loads};
    hint_zloc_feedback_slow(z, t, key, &obs);
}

/* the common case, a direct hit with nothing to do, returns at once; anything else goes to feedback.c */
static inline void hint_zloc_feedback(hint_zloc_t *z, struct sp *t, sp_key_t key, const hint_obs_t *obs)
{
    if (__builtin_expect(obs->outcome == SP_OBS_HIT && !obs->level && !SP_RD(z->duty), 1)) return;
    hint_zloc_feedback_by_(z, t, key, obs->leaf, obs->outcome, obs->hops, obs->level, obs->loads);
}

/*
 * Fit the whole hierarchy to the leaves in one go (fit.c): the seed, and tests. 0 on success; -1 if
 * there is nothing to index or memory ran out (the old hierarchy is kept). Call it from inside an
 * operation holding z->building, or while nothing runs; a relay in progress is dropped, the old
 * hierarchy is retired through EBR.
 */
int hint_zloc_build(hint_zloc_t *z, struct sp *t);

#endif
