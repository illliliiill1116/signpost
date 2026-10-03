/*
 * dmap.h -- direct-mapped hint table: the key space is cut into equal buckets,
 * each bucket remembers the leaf that contains its first key.
 *
 * Geometry. The table covers [base, base + nb * 2^shift) in projected key space
 * (sp_key_proj). Bucket b is [s, s + 2^shift) with s = base + (b << shift), so
 * finding a bucket is one subtraction and one shift. Keys outside the table have
 * no candidate.
 *
 * Entry (8 bytes), laid out from bit 0:
 *
 *     leaf  (IDX bits)   node number of the leaf containing s        0 = none
 *     next  (IDX bits)   node number of the first leaf that starts inside the bucket, if any
 *     q     (Q bits)     where that leaf starts, in units of 2^qshift, rounded UP; 0 = no next
 *
 * IDX = SP_ARENA_BITS (node numbers, mem.h), Q takes what is left. The value
 * DMAP_Q_SUB is never produced: it is reserved for sub-tables.
 *
 * Pick. With the two leaves of an entry, the key is sent to `next` when
 * (key - s) >> qshift >= q. Because q is rounded up, that implies
 * key >= next.lo: the choice is never wrong by more than the quantization gap
 * (then `leaf` is chosen and the tree walks one step right). Either pick has
 * lo <= key, which is all the valid-start lemma (hint.h) asks for.
 *
 * Keeping it useful (dmap.c; all of it only ever affects speed):
 *   on_split / on_unlink  leaf structure changed, locks held: rewrite the entries of the
 *                         buckets the new or surviving leaf now owns, at most SP_DMAP_SET_CAP of
 *                         them. Buckets beyond the budget keep pointing at a leaf with lo <= s.
 *   feedback              a landing that needed hops, or was rejected: one CAS repairs that bucket
 *                         from the leaf the operation really ended on. Plain hits do nothing.
 *   rebuild               by the reader that notices (single flight): no table yet and
 *                         SP_DMAP_MIN_LEAVES leaves exist; the table has too few buckets; or new
 *                         leaves keep appearing outside the covered key range. The old table goes
 *                         through EBR (mem.h), because operations in flight may still read it.
 */
#ifndef SP_HINT_DMAP_H
#define SP_HINT_DMAP_H

#include <stdlib.h>
#include <string.h>
#include "mem/mem.h"
#include "hint/types.h"

#define HINT_WANTS_FEEDBACK_dmap 1
#define HINT_WANTS_EVENTS_dmap   1
#define HINT_HAS_STATS_dmap      1

#include "hint/entry.h"

/* dmap uses the shared entry (hint/entry.h) under its own names */
#define DMAP_IDX_BITS HENT_IDX_BITS
#define DMAP_Q_BITS   HENT_Q_BITS
#define DMAP_Q_SUB    HENT_Q_SUB
#define dmap_qshift   hent_qshift
#define dmap_e_leaf   hent_e_leaf
#define dmap_e_next   hent_e_next
#define dmap_e_q      hent_e_q
#define dmap_make     hent_make
#define dmap_pick     hent_pick

typedef struct {
    uint64_t base;       /* projected key of the first bucket's start */
    uint64_t nb;         /* number of buckets */
    unsigned shift;      /* bucket width = 2^shift */
    uint64_t e[];        /* nb entries; relaxed atomic words */
} dmap_tab_t;

typedef struct {
    dmap_tab_t *cur;     /* NULL until the first build; release store / acquire load */
    uint32_t    want;    /* a rebuild is wanted; set by on_split, read by every feedback (read-mostly) */
    uint32_t    building;/* single flight */
    uint32_t    frozen;  /* tests: no repairs and no rebuilds, so on_split / on_unlink can be judged alone */
    char        pad[SP_CACHE_LINE - sizeof(void *) - 12];
    uint64_t    leaves;      /* leaves in the tree, kept by on_split / on_unlink */
    uint64_t    range_miss;  /* leaves created outside the table's key range since the last build */
    uint64_t    rebuilds;    /* statistics */
    uint64_t    repairs;
} hint_dmap_t;

/* ---- model interface (hint.h) ---- */

static inline void hint_dmap_init(hint_dmap_t *h, struct sp *t)
{
    (void)t;
    memset(h, 0, sizeof *h);
    h->leaves = 1;
}

/* no concurrent operations */
static inline void hint_dmap_free(hint_dmap_t *h)
{
    free(h->cur);
    h->cur = NULL;
}

static inline node_t *hint_dmap_land(hint_dmap_t *h, sp_key_t key)
{
    const dmap_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!tab) return NULL;
    HINT_COUNT_LOAD();                                      /* the entry (table header and entry share lines) */
    HINT_TOUCH(tab);
    uint64_t kp = sp_key_proj(key);
    if (kp < tab->base) return NULL;
    uint64_t b = (kp - tab->base) >> tab->shift;
    if (b >= tab->nb) return NULL;
    HINT_TOUCH(&tab->e[b]);
    uint64_t s = tab->base + (b << tab->shift);
    return node_from_index(dmap_pick(s, tab->shift, SP_RD(tab->e[b]), kp));
}

static inline void hint_dmap_stats(hint_dmap_t *h, hint_stats_t *st)
{
    const dmap_tab_t *tab = h->cur;
    st->bytes    = tab ? sizeof *tab + tab->nb * sizeof tab->e[0] : 0;
    st->rebuilds = h->rebuilds;
    st->repairs  = h->repairs;
}

void hint_dmap_on_split(hint_dmap_t *h, const hint_split_t *ev);
void hint_dmap_on_unlink(hint_dmap_t *h, const hint_unlink_t *ev);
void hint_dmap_feedback_slow(hint_dmap_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o);

static inline void hint_dmap_feedback(hint_dmap_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (__builtin_expect(o->outcome == SP_OBS_HIT && !o->level && !SP_RD(h->want), 1)) return;
    hint_dmap_feedback_slow(h, t, key, o);
}

/*
 * Rebuild the table from the current leaf chain (dmap.c). Returns 0 on success,
 * -1 if there is nothing to index (empty tree) or memory ran out; the old table
 * is kept then. Safe against concurrent lookups and maintenance (the old table
 * is retired through EBR when the epoch machinery is built, SP_FEAT_EBR; without
 * it the old table is freed at once, which is only right while nothing runs).
 * Call it from inside an operation or while nothing runs.
 */
int hint_dmap_build(hint_dmap_t *h, struct sp *t);

#endif
