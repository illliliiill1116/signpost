/*
 * pfx.h -- a data-driven hint: a small coarse array that names nodes above the leaves, and
 * prefix entries that name leaves where the accesses show they pay.
 *
 * What a hint saves is cache misses, and what it costs is cache misses (eval/README.md). The
 * upper levels of the tree are hot and nearly free; the level just above the leaves usually
 * is not, and the leaf itself never is. So:
 *
 *   coarse  an array over the key range, one 8-byte entry (hint/entry.h) per bucket of about
 *           SP_PFX_LPB leaves (well under a byte per leaf: it stays cached). An entry names the
 *           node ONE LEVEL ABOVE THE LEAVES that holds the bucket's start (the valid-start
 *           lemma allows any level, hint.h). Those nodes only ever split, so an entry stays
 *           valid for good and goes stale slowly. A landing costs that node and the leaf.
 *   fine    a set-associative table of prefix entries: (prefix start, prefix width) -> the
 *           leaf pair covering it (entry.h). A key looks for the prefix of the width its
 *           coarse bucket uses (`fs`, per bucket: regions of dense keys use narrow prefixes,
 *           sparse ones wide). A hit skips the level above the leaves. Which entries exist is
 *           decided by value: readers credit an entry when they use it (one in SP_PFX_CREDIT
 *           hits), costly landings offer a new one (one in SP_PFX_ADMIT), and an offer replaces
 *           the least valued way of a full set only once that way's value has been worn down
 *           to 0 by earlier offers. Hot regions keep their entries; cold ones lose them.
 *
 * Lookup: the coarse entry and its `fs` (same index, issued together, the array is cached),
 * then, if the bucket has fine entries, one 64-byte set of the fine table. So one possible
 * miss of the model's own, and the landing is the leaf (fine hit) or the node above it.
 * A fine entry need not exist: any coarse entry is a valid start, the fine one is only cheaper.
 *
 * Learning, all from what the operation already saw (never a walk of the tree):
 *   coarse entries   from obs.above, the node one level above the leaf the operation went
 *                    through: one sp_node_read and a CAS, when the landing was not perfect.
 *   crowded buckets  a coarse landing that had to walk 2+ nodes right: the bucket holds too
 *                    many nodes of that level. It is marked, and from then on keys of the
 *                    bucket that have no fine entry descend from the root (no wasted walk);
 *                    its fine entries carry it.
 *   fine entries     offered from obs.leaf; repaired from obs.leaf when they needed a step;
 *                    a fine landing that walked 2+ leaves narrows the bucket's prefixes (fs
 *                    -= 2 bits). Narrowing is one-way in this version (no widening after drift).
 *   growth           when the tree has grown (leaf count from the split events) or keys keep
 *                    landing outside the range, the coarse array is re-gridded FROM ITSELF:
 *                    a new bucket inherits the node its old bucket would have picked for its
 *                    start (lo <= old start <= new start: still valid), and the fine table is
 *                    rehashed into a bigger one. O(size of the arrays); no leaf chain walk.
 *                    Old arrays go through EBR.
 * The events only count leaves and extend the key range: no table work under locks.
 */
#ifndef SP_HINT_PFX_H
#define SP_HINT_PFX_H

#include <stdlib.h>
#include <string.h>
#include "mem/mem.h"
#include "hint/entry.h"
#include "hint/types.h"

#define HINT_WANTS_FEEDBACK_pfx 1
#define HINT_WANTS_EVENTS_pfx   1
#define HINT_HAS_STATS_pfx      1

#define PFX_WAYS     4
#define PFX_FS_MIN   6                 /* narrowest prefix: 64 projected keys (the tag keeps its width in the low 6 bits) */
#define PFX_CROWDED  0x80              /* in fs[]: coarse landings of this bucket walk too far */
#define PFX_FS_MASK  0x3f

typedef struct pfx_coarse {
    uint64_t base;                     /* projected key of bucket 0's start */
    uint64_t nb;                       /* buckets */
    unsigned shift;                    /* bucket width 2^shift */
    unsigned pad_;
    uint8_t *fs;                       /* per bucket: fine prefix width (log2), 0 = none; | PFX_CROWDED */
    uint64_t e[];                      /* nb entries (entry.h): a node one level above the leaves, any node with lo <= s */
} pfx_coarse_t;

typedef struct { uint64_t tag, e; } pfx_way_t;   /* tag = prefix start | width (0 = empty); e: entry.h leaf pair */

typedef struct pfx_fine {
    uint64_t  mask;                    /* sets - 1 */
    uint8_t  *val;                     /* PFX_WAYS per set: the ways' values (touched by sampled feedback only) */
    char      pad_[SP_CACHE_LINE - 16];
    pfx_way_t w[];                     /* PFX_WAYS per set; a set is one cache line */
} pfx_fine_t;

_Static_assert(PFX_WAYS * sizeof(pfx_way_t) == SP_CACHE_LINE, "a fine set is one cache line");

/* what the landing used, for the feedback of the same operation (same thread) */
enum { PFX_NONE, PFX_COARSE, PFX_FINE_MISS, PFX_FINE };
typedef struct {
    uint64_t            key;           /* the key's projection (state holds no keys, key.h) */
    const pfx_coarse_t *coarse;        /* the arrays the landing read: feedback ignores the record if they changed */
    const pfx_fine_t   *fine;
    pfx_way_t          *way;           /* PFX_FINE: the way used */
    uint64_t            b;             /* the coarse bucket (PFX_COARSE and later) */
    uint64_t            rng;           /* sampling; fixed seed, so evaluation runs repeat exactly */
    uint8_t             kind;
} pfx_tl_t;
extern __thread pfx_tl_t pfx_tl;

typedef struct {
    pfx_coarse_t *coarse;              /* release store / acquire load; NULL until the first build */
    pfx_fine_t   *fine;
    uint32_t      want;                /* maintenance wanted (growth); read by every feedback */
    uint32_t      building;            /* single flight */
    uint32_t      frozen;              /* tests: no learning at all */
    char          pad_[SP_CACHE_LINE - 2 * sizeof(void *) - 12];
    uint64_t      leaves;              /* from the events */
    uint64_t      grow_at;             /* leaves at which the arrays are re-sized */
    uint64_t      kmin, kmax;          /* projected keys seen (split fences, sampled operation keys) */
    uint64_t      range_miss;          /* sampled keys above the coarse range since the last grid */
    uint64_t      grids, repairs, admits, bytes;   /* statistics */
} hint_pfx_t;

static inline void hint_pfx_init(hint_pfx_t *h, struct sp *t)
{
    (void)t;
    memset(h, 0, sizeof *h);
    h->leaves  = 1;
    h->grow_at = SP_PFX_MIN_LEAVES;
    h->kmin    = UINT64_MAX;
}

void hint_pfx_free(hint_pfx_t *h);

/* a full mix: tags are prefix starts, multiples of large powers of two, so the low and middle bits of a
   plain multiplicative hash would depend on the width alone and put every prefix of a width in one set */
static inline uint64_t pfx_hash(uint64_t tag)
{
    tag ^= tag >> 33; tag *= 0xff51afd7ed558ccdull;
    tag ^= tag >> 33; tag *= 0xc4ceb9fe1a85ec53ull;
    return tag ^ (tag >> 33);
}
static inline uint64_t pfx_mask(unsigned w)    { return w >= 64 ? ~0ull : ((uint64_t)1 << w) - 1; }

static inline node_t *hint_pfx_land(hint_pfx_t *h, sp_key_t key)
{
    const pfx_coarse_t *c = __atomic_load_n(&h->coarse, __ATOMIC_ACQUIRE);
    pfx_tl.key    = sp_key_proj(key);
    pfx_tl.kind   = PFX_NONE;
    pfx_tl.coarse = c;
    if (!c) return NULL;
    HINT_COUNT_LOAD();
    HINT_TOUCH(c);
    uint64_t x = sp_key_proj(key);
    if (x < c->base) return NULL;
    uint64_t b = (x - c->base) >> c->shift;
    if (b >= c->nb) b = c->nb - 1;                      /* above the range: the last bucket's node is still below the key */
    HINT_TOUCH(&c->e[b]);
    HINT_TOUCH_PAR(&c->fs[b]);                          /* same index: both loads are issued at once */
    uint64_t e  = SP_RD(c->e[b]);
    unsigned fb = SP_RD(c->fs[b]), fs = fb & PFX_FS_MASK;
    pfx_tl.b    = b;
    pfx_tl.kind = PFX_COARSE;
    if (fs) {
        const pfx_fine_t *f = __atomic_load_n(&h->fine, __ATOMIC_ACQUIRE);
        pfx_tl.fine = f;
        if (f) {
            uint64_t s = x & ~pfx_mask(fs), tag = s | fs;
            pfx_way_t *set = (pfx_way_t *)&f->w[(pfx_hash(tag) & f->mask) * PFX_WAYS];
            HINT_COUNT_LOAD();
            HINT_TOUCH_RANGE(set, PFX_WAYS * sizeof *set);
            pfx_tl.kind = PFX_FINE_MISS;
            for (int i = 0; i < PFX_WAYS; i++) {
                if (SP_RD_ACQ(set[i].tag) != tag) continue;
                node_t *n = node_from_index(hent_pick(s, fs, SP_RD(set[i].e), x));
                if (n) {
                    pfx_tl.kind = PFX_FINE;
                    pfx_tl.way  = &set[i];
                    return n;
                }
                break;                                  /* the entry has nothing below the key: the coarse one */
            }
        }
    }
    if (fb & PFX_CROWDED) return NULL;                  /* the coarse node would walk too far: descend */
    return node_from_index(hent_pick(c->base + (b << c->shift), c->shift, e, x));
}

static inline uint64_t pfx_rnd(void)
{
    uint64_t s = pfx_tl.rng ? pfx_tl.rng : 0x2545F4914F6CDD1Dull;
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    return pfx_tl.rng = s;
}

void hint_pfx_on_split(hint_pfx_t *h, const hint_split_t *ev);
void hint_pfx_on_unlink(hint_pfx_t *h, const hint_unlink_t *ev);
void hint_pfx_feedback_slow(hint_pfx_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o);

static inline void hint_pfx_feedback(hint_pfx_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (__builtin_expect(o->outcome == SP_OBS_HIT && !o->level && !SP_RD(h->want), 1)) {
        /* the leaf itself: credit the fine entry that named it, now and then */
        if (pfx_tl.kind == PFX_FINE && pfx_tl.key == sp_key_proj(key) && pfx_rnd() % SP_PFX_CREDIT == 0) {
            const pfx_fine_t *f = pfx_tl.fine;
            if (f == __atomic_load_n(&h->fine, __ATOMIC_ACQUIRE)) {
                uint8_t *v = &f->val[pfx_tl.way - f->w];
                HINT_TOUCH(v);
                uint8_t x = SP_RD(*v);
                if (x < 255) SP_WR(*v, (uint8_t)(x + 1));   /* racy increments: a lost credit is harmless */
            }
        }
        return;
    }
    hint_pfx_feedback_slow(h, t, key, o);
}

static inline void hint_pfx_stats(hint_pfx_t *h, hint_stats_t *st)
{
    st->bytes    = h->bytes;
    st->rebuilds = h->grids;
    st->repairs  = h->repairs + h->admits;
}

#endif
