/*
 * zloc.h -- zoom with local and relayed maintenance: a hierarchy of tables fitted to the leaves (lookups are
 * zoom's), but no change is ever made in one go: a region that has gone bad is refitted on its own, and
 * what is big is done a little per operation (a relay).
 *
 * The flat direct-mapped table (dmap) cuts the key space into equal buckets, which
 * is right only when keys are spread evenly: where they clump, one bucket spans
 * dozens of leaves and the lookup walks or gives up. Zloc keeps the idea (one
 * subtraction and one shift find the bucket) and fixes the geometry:
 *
 *   - a table covers [base, base + nb * 2^shift) and holds nb entries (hint/entry.h);
 *   - a bucket that contains SP_ZLOC_T or more leaf starts does not get a leaf
 *     pair but a pointer to a table of its own, whose range is fitted to exactly
 *     those leaf starts (first to last), not to the parent bucket. The zloc goes
 *     straight to the cluster instead of halving its way there, so even a dense
 *     block in an otherwise empty half of the key space is two levels down;
 *   - a sub-table has a `pre` entry for the keys of the parent bucket below its
 *     base (they belong to the leaf the bucket started in); keys above its last
 *     bucket take that last bucket. The top table has neither: outside its range
 *     there is no candidate.
 *
 * Every entry only ever needs to name a leaf whose lo <= the bucket's start, so the
 * hierarchy, like any table model, can be stale or wrong without affecting results
 * (valid-start lemma, hint.h).
 *
 * Keeping it up to date (only ever affects speed). Small changes are local and immediate, big ones are
 * relayed: sampled operations each do a small share (SP_ZLOC_RELAY_STEP units, about a microsecond), the
 * last one publishes the result with one CAS, and until then readers use what is there. The only build in
 * one go is the seed, at SP_ZLOC_MIN_LEAVES leaves (and hint_zloc_build, for tests). Entries made from what
 * a relay read earlier miss the splits and unlinks that came later: they are hints, and repair takes them up.
 *
 * Files:
 *   tab.h       a table, the lens (projections past a shared prefix), the landing: the read side
 *   relay.h     the state of a relay and of the tables it builds
 *   internal.h  what the files below share
 *   tab.c       freeing, retiring and sizing the hierarchy
 *   events.c    on_split / on_unlink: under the tree's locks, a bounded rewrite of leaf-pair entries
 *   feedback.c  repair, deepen and refit from bad landings, sampling, and the duty of sampled operations
 *   fit.c       the fit relay: a table fitted to the leaves of a range (the whole tree, or one bucket)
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
    zloc_tab_t *cur;     /* the top table; NULL until the seed; release store / acquire load */
    uint32_t    duty;    /* something to do for sampled operations (seed, relay): read by every feedback */
    uint32_t    want_whole; /* a whole-tree fit is wanted (on_split): the seed, or the tree has doubled since the last */
    uint32_t    frozen;  /* tests: no repairs and no relays, so on_split / on_unlink can be judged alone */
    char        pad[SP_CACHE_LINE - sizeof(void *) - 12];
    uint32_t    building;/* single flight; a line of its own: trying it must not take the line land() reads */
    char        pad2[SP_CACHE_LINE - 4];
    uint64_t    leaves;      /* leaves in the tree, kept by on_split / on_unlink */
    uint64_t    built_leaves;/* leaves when the top table was last fitted */
    uint64_t    rebuilds;    /* statistics: builds in one go (the seed) */
    uint64_t    repairs;     /* entries repaired */
    uint64_t    deepened;    /* tables grown by feedback */
    uint64_t    refits, relays;
    uint64_t    rng;         /* sampling (shared, racy: only its spread matters) */
    zloc_relay_t relay;
} hint_zloc_t;

static inline void hint_zloc_init(hint_zloc_t *h, struct sp *t)
{
    (void)t;
    memset(h, 0, sizeof *h);
    h->leaves = 1;
}

void hint_zloc_free_tree(void *top);     /* a table and every sub-table below it */
void hint_zloc_relay_abandon(hint_zloc_t *h);   /* drop a relay in progress (no concurrent operations, or h->building) */

/* no concurrent operations */
static inline void hint_zloc_free(hint_zloc_t *h)
{
    hint_zloc_relay_abandon(h);
    hint_zloc_free_tree(h->cur);
    h->cur = NULL;
}


static inline node_t *hint_zloc_land(hint_zloc_t *h, sp_key_t key)
{
    const zloc_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!tab) return NULL;
    HINT_COUNT_LOAD();                                      /* table header and entry share cache lines */
    HINT_TOUCH(tab);
    if (__builtin_expect(tab->off != 0, 0)) return zloc_land_lens_(tab, key);
    return zloc_land_at(tab, sp_key_proj(key));
}

void hint_zloc_stats(hint_zloc_t *h, hint_stats_t *st);   /* walks the hierarchy for its size: not for hot paths */

void hint_zloc_on_split(hint_zloc_t *h, const hint_split_t *ev);
void hint_zloc_on_unlink(hint_zloc_t *h, const hint_unlink_t *ev);
void hint_zloc_feedback_slow(hint_zloc_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o);

static inline void hint_zloc_feedback(hint_zloc_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (__builtin_expect(o->outcome == SP_OBS_HIT && !o->level && !SP_RD(h->duty), 1)) return;
    hint_obs_t c = *o;                                      /* only a copy escapes: the caller's obs can live in registers */
    hint_zloc_feedback_slow(h, t, key, &c);
}

/*
 * Fit the whole hierarchy to the leaves in one go (fit.c): the seed, and tests. 0 on success; -1 if
 * there is nothing to index or memory ran out (the old hierarchy is kept). Call it from inside an
 * operation holding h->building, or while nothing runs; a relay in progress is dropped, the old
 * hierarchy is retired through EBR.
 */
int hint_zloc_build(hint_zloc_t *h, struct sp *t);

#endif
