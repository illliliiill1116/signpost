/*
 * zloc.h -- zoom with local and relayed maintenance: the same hierarchy of fitted tables
 * (lookups are zoom's), but no change is ever made in one go: a region that has gone bad is
 * refitted on its own, and what is big is done a little per operation (a relay). What follows
 * up to "Keeping it up to date" is zoom's design.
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
 * Keeping it up to date (zloc.c; only ever affects speed). Zoom rebuilt everything whenever a
 * region drifted, in one go: an operation that triggered it stalled for the whole leaf chain. Zloc
 * never does that. Small changes are local and immediate, big ones are relayed: sampled operations
 * each do a small share (SP_ZLOC_RELAY_STEP units, about a microsecond), the last one publishes the
 * result with one CAS, and until then readers use what is there.
 *   on_split / on_unlink  as zoom: locks held, rewrite at most SP_ZLOC_SET_CAP leaf-pair entries.
 *   repair                a landing that needed hops or was rejected: one CAS on the entry that served it.
 *   deepen                a landing that needed 2+ steps or gave up in a leaf-pair bucket: the bucket
 *                         becomes a table fitted to the leaves that start in it, walked from the entry's
 *                         leaf. More than SP_ZLOC_DEEPEN_CAP of them: a fit relay instead.
 *   refit                 bad landings of a sub-table (keys above its fitted range) are counted, one in
 *                         four (reader sampling); at a quarter of its bucket count, the sub-table is fitted
 *                         again to the leaves of its parent bucket: at once if it is small, else by relay.
 *   fit relay             a table fitted to the leaves of a key range (the whole tree, once it has doubled
 *                         since the top table was fitted or its top table has run far ahead of it; or one
 *                         bucket, see above). The leaves are listed
 *                         through the level-1 nodes above them (sp_node_kids: one read per hundred leaves
 *                         or so), a few nodes per step, the walk resuming each step from a fresh descent to
 *                         the key it had reached; the whole tree's range also needs its smallest and
 *                         largest key (sp_node_read of the first and last leaves that hold keys). Then the
 *                         tables are built a few buckets per step (an explicit stack, sub-tables as they
 *                         come), privately, and published with one CAS: the top table by replacing
 *                         h->cur, a bucket by locating it again from h->cur (what was there may have
 *                         changed meanwhile; then the work is dropped). Nothing is shared with the live
 *                         tables, so deepen and refit go on meanwhile (not on the relay's own bucket).
 *   copy relay            keys above the top table: a top table with twice the buckets of the same width,
 *                         the old entries copied, sub-tables moved over (the old array alone goes through
 *                         EBR), the new buckets empty until repairs fill them. A range that keeps moving up
 *                         (a sliding window) leaves a skeleton of empty leaves below (the tree keeps the
 *                         first leaf of every parent): so the relay first walks up from the lowest bucket
 *                         reading the leaf each entry names (sp_node_read: its key count; where keys live
 *                         at the low end, one read) and drops the buckets up to the first whose leaf holds
 *                         keys; then the rest gets a quarter more instead of twice. Sub-tables move, so
 *                         deepen and refit wait for it. A top table that already has 4 times the buckets
 *                         the leaves call for (keys that leap over voids) gets a fit relay instead.
 * Lens. A table works on 64-bit projections of the keys, and a projection that starts at the first key
 * byte says nothing when the keys share a long prefix (URLs, paths, composite keys: every key would land in
 * one bucket). So the hierarchy projects from an offset: a whole-tree fit reads the smallest and largest
 * key (the first and last leaves holding keys) and takes their common prefix, less SP_ZLOC_LENS_ROOM bytes
 * kept as room for keys that come later beyond either end. Every key between those two shares that prefix,
 * and its projection is the 8 bytes after it (sp_key_proj_at); a key below the prefix projects to 0, one
 * above to UINT64_MAX, which keeps the projection monotone over all keys (lossy, as always: only speed
 * depends on it). The offset and the prefix (as projections: models hold no keys) live behind the top
 * table's entries and are copied with it; offset 0 is the plain sp_key_proj. When keys outside the prefix
 * are in the tree (feedback sees them in the leaf it reached), the whole tree is fitted again.
 * The only build in one go is the seed, at SP_ZLOC_MIN_LEAVES leaves (and hint_zloc_build, for tests).
 * Entries made from what a relay read earlier miss the splits and unlinks that came later: they are
 * hints, and repair takes them up.
 */
#ifndef SP_HINT_ZLOC_H
#define SP_HINT_ZLOC_H

#include <stdlib.h>
#include <string.h>
#include "mem/mem.h"
#include "hint/entry.h"
#include "hint/types.h"

#define HINT_WANTS_FEEDBACK_zloc 1
#define HINT_WANTS_EVENTS_zloc   1
#define HINT_HAS_STATS_zloc      1

typedef struct zloc_tab {
    uint64_t base;       /* projected key of the first bucket's start */
    uint64_t nb;         /* number of buckets */
    uint64_t pre;        /* entry for keys below base (sub-tables only): a leaf, never a pointer */
    unsigned shift;      /* bucket width = 2^shift */
    unsigned depth;      /* 0 for the top table */
    uint32_t bad;        /* sampled bad landings since the table was built (racy counter: hints only) */
    uint32_t off;        /* the top table: its lens' offset (0: plain projections); 0 in sub-tables */
    uint64_t e[];        /* nb entries; relaxed atomic words. A top table's lens follows them */
} zloc_tab_t;

/* the projection of a hierarchy (Lens, above): keys project from byte `off`; the prefix is pw (bytes [0, off), big-endian words) */
#define ZLOC_PW ((SP_KEY_MAX_LEN + 7) / 8)
typedef struct {
    uint32_t off;
    uint32_t spare;
    uint64_t pw[ZLOC_PW];
} zloc_lens_t;

static inline const zloc_lens_t *zloc_lens(const zloc_tab_t *top) { return (const zloc_lens_t *)&top->e[top->nb]; }

/* the projection of key under lens L; *side: -1 below the prefix, 1 above, 0 sharing it */
static inline uint64_t zloc_proj_side(const zloc_lens_t *L, sp_key_t key, int *side)
{
    uint32_t off = L->off, i = 0;
    *side = 0;
    if (!off) return sp_key_proj(key);
    for (; i < off / 8 + (off % 8 != 0); i++) {
        uint64_t m = 8 * (i + 1) <= off ? ~(uint64_t)0 : ~(uint64_t)0 << (64 - 8 * (off % 8));
        uint64_t w = sp_key_proj_at(key, 8 * i) & m;
        if (w != L->pw[i]) {
            *side = w < L->pw[i] ? -1 : 1;
            return w < L->pw[i] ? 0 : UINT64_MAX;
        }
    }
    return sp_key_proj_at(key, off);
}
static inline uint64_t zloc_proj_l(const zloc_lens_t *L, sp_key_t key) { int s; return zloc_proj_side(L, key, &s); }
/* out of line: inlined into hint_zloc_land, the lens loop alone cost 6% of a get on 8-byte keys */
static __attribute__((noinline, cold)) uint64_t zloc_proj_lens_(const zloc_tab_t *top, sp_key_t key)
{
    return zloc_proj_l(zloc_lens(top), key);
}
/* the projection of key in the hierarchy under top table `top` */
static inline uint64_t zloc_proj(const zloc_tab_t *top, sp_key_t key)
{
    return __builtin_expect(!top->off, 1) ? sp_key_proj(key) : zloc_proj_lens_(top, key);
}

/* tables being built from fences, a bucket at a time (zloc.c) */
typedef struct {
    zloc_tab_t *tab;
    uint64_t    b;       /* next bucket to fill */
    size_t      from, to;/* the fences of this table are among [from, to); fence `from` starts at or below bucket b */
} zloc_frame_t;

typedef struct {
    const zloc_lens_t *lens;   /* a whole-tree build: the lens its top table gets */
    hint_fence_t *f;     /* f[0] holds the range's start, f[1..] start inside it, strictly increasing */
    uint64_t     *fp;    /* their projected starts; fp[0] = 0 */
    size_t        n, cap;
    zloc_frame_t  st[SP_ZLOC_MAXDEPTH + 2];
    unsigned      sp;
    zloc_tab_t   *root;
    void        **made;  /* every table allocated, so that a partial build can be dropped */
    size_t        nmade, cap_made;
    uint64_t      bytes, tables, max_depth;
} zloc_build_t;

enum { ZLOC_IDLE, ZLOC_COPY, ZLOC_FIT };
enum { ZLOC_WALK, ZLOC_KMIN, ZLOC_KMAX, ZLOC_BUILD, ZLOC_PROBE };

/* a relay (zloc.c); every field belongs to whoever holds h->building */
typedef struct {
    int         kind;
    zloc_tab_t *src;     /* the top table being replaced (copy; fit of the whole tree); compared, not read, after a fit starts */
    /* copy */
    zloc_tab_t *dst;     /* the new top table (NULL while seeking) */
    uint64_t    off;     /* dst bucket j is src bucket off + j (src buckets below off are dropped) */
    uint64_t    nb;
    uint64_t    filled;  /* dst buckets [0, filled) are done */
    uint64_t    drop;    /* src buckets [0, drop) have been searched for sub-tables to retire */
    int         seek;    /* off is still being sought */
    void      **trees;   /* sub-tables of dropped buckets: retired at publish */
    size_t      ntrees, cap_trees;
    uint64_t    bytes;
    /* fit */
    int         whole;   /* the whole tree (replaces the top table); else bucket [rs, re) of a table at depth pd, width 2^psh */
    uint64_t    rs, re;
    unsigned    pd, psh;
    uint64_t    was;     /* the bucket's entry if it was a sub-table (it must still be at publish), else 0 */
    int         phase;
    uint64_t    resume;  /* the walk goes on from the level-1 node that covers the key with this projection */
    node_t     *walk;    /* the level-1 node that starts at resume, if the last step got there (checked before use) */
    size_t      at;      /* kmin / kmax: the fence reached */
    uint64_t    kmin, kmax;    /* projections of the smallest and largest key */
    zloc_lens_t lens;    /* the projection the relay works in: a whole-tree fit's own (ZLOC_PROBE), else the top table's */
    zloc_build_t b;
} zloc_relay_t;

typedef struct {
    zloc_tab_t *cur;     /* the top table; NULL until the seed; release store / acquire load */
    uint32_t    duty;    /* something to do for sampled operations (seed, relay): read by every feedback */
    uint32_t    want;    /* the seed is wanted (set by on_split) */
    uint32_t    grow;    /* the tree has doubled since the top table was fitted */
    uint32_t    frozen;  /* tests: no repairs and no relays, so on_split / on_unlink can be judged alone */
    char        pad[SP_CACHE_LINE - sizeof(void *) - 16];
    uint32_t    building;/* single flight; a line of its own: trying it must not take the line land() reads */
    char        pad2[SP_CACHE_LINE - 4];
    uint64_t    leaves;      /* leaves in the tree, kept by on_split / on_unlink */
    uint64_t    built_leaves;/* leaves when the top table was last fitted */
    uint64_t    rebuilds;    /* statistics: builds in one go (the seed) */
    uint64_t    repairs;     /* entries repaired */
    uint64_t    deepened;    /* tables grown by feedback */
    uint64_t    refits, relays;
    uint64_t    rng;         /* sampling (shared, racy: only its spread matters) */
    uint64_t    bytes;       /* memory held by cur and everything below it */
    uint64_t    tables;
    uint64_t    max_depth;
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

/* the walk down the tables from tab for projected key kp (hint_zloc_land) */
static inline __attribute__((always_inline)) node_t *zloc_land_at(const zloc_tab_t *tab, uint64_t kp)
{
    if (kp < tab->base) return NULL;
    uint64_t b = (kp - tab->base) >> tab->shift;
    if (b >= tab->nb) return NULL;
    for (;;) {
        HINT_TOUCH(&tab->e[b]);
        uint64_t e = SP_RD_ACQ(tab->e[b]);                  /* acquire: a sub-table's contents were published by the CAS */
        if (!hent_is_sub(e))
            return node_from_index(hent_pick(tab->base + (b << tab->shift), tab->shift, e, kp));
        const zloc_tab_t *sub = hent_sub_ptr(e);
        HINT_COUNT_LOAD();
        HINT_TOUCH(sub);
        if (kp < sub->base) return node_from_index(hent_e_leaf(SP_RD(sub->pre)));
        tab = sub;
        b = (kp - tab->base) >> tab->shift;
        if (b >= tab->nb) b = tab->nb - 1;                  /* above the fitted range: the last bucket */
    }
}

/* a hierarchy with a lens: the whole landing out of line, so that the common one has no call in it (a call
   on a cold branch inside the inlined landing still cost 3% of a get on 8-byte keys) */
static __attribute__((noinline, cold)) node_t *zloc_land_lens_(const zloc_tab_t *tab, sp_key_t key)
{
    return zloc_land_at(tab, zloc_proj_l(zloc_lens(tab), key));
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

static inline void hint_zloc_stats(hint_zloc_t *h, hint_stats_t *st)
{
    st->bytes    = h->bytes;
    st->rebuilds = h->rebuilds;
    st->repairs  = h->repairs + h->refits + h->relays + h->deepened;
}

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
 * Fit the whole hierarchy to the leaves in one go (zloc.c): the seed, and tests. 0 on success; -1 if
 * there is nothing to index or memory ran out (the old hierarchy is kept). Call it from inside an
 * operation holding h->building, or while nothing runs; a relay in progress is dropped, the old
 * hierarchy is retired through EBR when the epoch machinery is built (SP_FEAT_EBR), else freed at once.
 */
int hint_zloc_build(hint_zloc_t *h, struct sp *t);

#endif
