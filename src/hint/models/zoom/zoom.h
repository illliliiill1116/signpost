/*
 * zoom.h -- a hierarchy of tables, each one fitted to the leaves it holds.
 *
 * The flat direct-mapped table (dmap) cuts the key space into equal buckets, which
 * is right only when keys are spread evenly: where they clump, one bucket spans
 * dozens of leaves and the lookup walks or gives up. Zoom keeps the idea (one
 * subtraction and one shift find the bucket) and fixes the geometry:
 *
 *   - a table covers [base, base + nb * 2^shift) and holds nb entries (hint/entry.h);
 *   - a bucket that contains SP_ZOOM_T or more leaf starts does not get a leaf
 *     pair but a pointer to a table of its own, whose range is fitted to exactly
 *     those leaf starts (first to last), not to the parent bucket. The zoom goes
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
 * Keeping it up to date (zoom.c; like dmap, only ever affects speed):
 *   on_split / on_unlink  locks held: rewrite the leaf-pair entries of the buckets (at any level)
 *                         whose start the new or surviving leaf now owns, at most SP_ZOOM_SET_CAP;
 *                         fix the bucket that contains the new leaf's start. Sub-table pointers are
 *                         never overwritten: only a rebuild drops tables, through EBR.
 *   feedback              a landing that needed hops or was rejected: one CAS repairs the leaf-pair
 *                         entry that served the key, from the leaf the operation really ended on.
 *   deepen                a landing that needed 2+ steps or gave up: the bucket holds several leaf starts
 *                         the entry cannot tell apart, so the reader builds a table for them from the
 *                         leaves it walks and CASes it over the entry (bounded by SP_ZOOM_DEEPEN_CAP).
 *   rebuild               by the reader that notices (single flight): no hierarchy yet and
 *                         SP_ZOOM_MIN_LEAVES leaves exist; the tree doubled since the last build;
 *                         or new leaves keep appearing outside the top table's range.
 */
#ifndef SP_HINT_ZOOM_H
#define SP_HINT_ZOOM_H

#include <stdlib.h>
#include <string.h>
#include "mem/mem.h"
#include "hint/entry.h"
#include "hint/types.h"

#define HINT_WANTS_FEEDBACK_zoom 1
#define HINT_WANTS_EVENTS_zoom   1
#define HINT_HAS_STATS_zoom      1

typedef struct zoom_tab {
    uint64_t base;       /* projected key of the first bucket's start */
    uint64_t nb;         /* number of buckets */
    uint64_t pre;        /* entry for keys below base (sub-tables only): a leaf, never a pointer */
    unsigned shift;      /* bucket width = 2^shift */
    unsigned depth;      /* 0 for the top table */
    uint64_t e[];        /* nb entries; relaxed atomic words */
} zoom_tab_t;

typedef struct {
    zoom_tab_t *cur;     /* the top table; NULL until the first build; release store / acquire load */
    uint32_t    want;    /* a rebuild is wanted; set by on_split, read by every feedback (read-mostly) */
    uint32_t    building;/* single flight */
    uint32_t    frozen;  /* tests: no repairs and no rebuilds, so on_split / on_unlink can be judged alone */
    char        pad[SP_CACHE_LINE - sizeof(void *) - 12];
    uint64_t    leaves;      /* leaves in the tree, kept by on_split / on_unlink */
    uint64_t    built_leaves;/* leaves at the last build */
    uint64_t    range_miss;  /* leaves created outside the top table's range since the last build */
    uint64_t    rebuilds;    /* statistics */
    uint64_t    repairs;
    uint64_t    deepened;    /* tables grown by feedback since the last build */
    uint64_t    bytes;       /* memory held by cur and everything below it, at the last build */
    uint64_t    tables;
    uint64_t    max_depth;
} hint_zoom_t;

static inline void hint_zoom_init(hint_zoom_t *h, struct sp *t)
{
    (void)t;
    memset(h, 0, sizeof *h);
    h->leaves = 1;
}

void hint_zoom_free_tree(void *top);     /* a table and every sub-table below it */

/* no concurrent operations */
static inline void hint_zoom_free(hint_zoom_t *h)
{
    hint_zoom_free_tree(h->cur);
    h->cur = NULL;
}

static inline node_t *hint_zoom_land(hint_zoom_t *h, sp_key_t key)
{
    const zoom_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!tab) return NULL;
    HINT_COUNT_LOAD();                                      /* table header and entry share cache lines */
    HINT_TOUCH(tab);
    uint64_t kp = sp_key_proj(key);
    if (kp < tab->base) return NULL;
    uint64_t b = (kp - tab->base) >> tab->shift;
    if (b >= tab->nb) return NULL;
    for (;;) {
        HINT_TOUCH(&tab->e[b]);
        uint64_t e = SP_RD_ACQ(tab->e[b]);                  /* acquire: a sub-table's contents were published by the CAS */
        if (!hent_is_sub(e))
            return node_from_index(hent_pick(tab->base + (b << tab->shift), tab->shift, e, kp));
        const zoom_tab_t *sub = hent_sub_ptr(e);
        HINT_COUNT_LOAD();
        HINT_TOUCH(sub);
        if (kp < sub->base) return node_from_index(hent_e_leaf(SP_RD(sub->pre)));
        tab = sub;
        b = (kp - tab->base) >> tab->shift;
        if (b >= tab->nb) b = tab->nb - 1;                  /* above the fitted range: the last bucket */
    }
}

static inline void hint_zoom_stats(hint_zoom_t *h, hint_stats_t *st)
{
    st->bytes    = h->bytes;
    st->rebuilds = h->rebuilds;
    st->repairs  = h->repairs;
}

void hint_zoom_on_split(hint_zoom_t *h, const hint_split_t *ev);
void hint_zoom_on_unlink(hint_zoom_t *h, const hint_unlink_t *ev);
void hint_zoom_feedback_slow(hint_zoom_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o);

static inline void hint_zoom_feedback(hint_zoom_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (__builtin_expect(o->outcome == SP_OBS_HIT && !o->level && !SP_RD(h->want), 1)) return;
    hint_zoom_feedback_slow(h, t, key, o);
}

/*
 * Rebuild the hierarchy from the current leaf chain (zoom.c). 0 on success; -1 if there is
 * nothing to index or memory ran out (the old hierarchy is kept). Call it from inside an
 * operation or while nothing runs; the old hierarchy is retired through EBR when the epoch
 * machinery is built (SP_FEAT_EBR), else freed at once.
 */
int hint_zoom_build(hint_zoom_t *h, struct sp *t);

#endif
