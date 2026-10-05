/*
 * tab.h -- a table of the hierarchy, the lens it projects keys with, and the landing down the tables:
 * everything a reader touches (zloc.h has the design).
 *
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
 */
#ifndef SP_HINT_ZLOC_TAB_H
#define SP_HINT_ZLOC_TAB_H

#include "hint/entry.h"
#include "hint/types.h"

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

/* the projected key where bucket b of tab starts */
static inline uint64_t zloc_bucket_start(const zloc_tab_t *tab, uint64_t b) { return tab->base + (b << tab->shift); }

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
            return node_from_index(hent_pick(zloc_bucket_start(tab, b), tab->shift, e, kp));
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

#endif
