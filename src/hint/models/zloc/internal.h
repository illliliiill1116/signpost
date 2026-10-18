/* internal.h -- what the zloc files share: small helpers, locating an entry, and the calls between files */
#ifndef SP_HINT_ZLOC_INTERNAL_H
#define SP_HINT_ZLOC_INTERNAL_H

#include "hint/models/zloc/zloc.h"

static inline unsigned ceil_log2(uint64_t x) { return x <= 1 ? 0 : 64 - (unsigned)__builtin_clzll(x - 1); }

/* bytes of a table of nbuckets buckets, rounded to whole cache lines; with a lens (the top table, a deeper lens) after the entries */
static inline size_t tab_bytes(uint64_t nbuckets, int has_lens)
{
    size_t bytes = sizeof(zloc_tab_t) + nbuckets * sizeof(uint64_t) + (has_lens ? sizeof(zloc_lens_t) : 0);
    return (bytes + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1);
}

/* the node number of n, 0 for none: what an entry stores */
static inline uint32_t node_number(node_t *n) { return n ? node_index(n) : 0; }

/* where the bucket that starts at `start` (width 2^shift) ends: UINT64_MAX if past the top of the key space */
static inline uint64_t bucket_end(uint64_t start, unsigned shift)
{
    /* (shift >= 63 first: the shift below is then never taken, and a wider bucket reaches the top anyway) */
    return shift >= 63 || start + ((uint64_t)1 << shift) < start ? UINT64_MAX : start + ((uint64_t)1 << shift);
}

/* bucket `bucket` of tab, which projects with `lens`, as a fit's target (old_entry: its entry if a sub-table, else 0) */
static inline zloc_bucket_t bucket_of(const zloc_tab_t *tab, const zloc_lens_t *lens, uint64_t bucket, uint64_t old_entry)
{
    uint64_t      start = zloc_bucket_start(tab, bucket);
    zloc_bucket_t b = {.start = start, .end = bucket_end(start, tab->shift), .depth = tab->depth, .shift = tab->shift,
                       .old_entry = old_entry};
    memcpy(&b.lens, lens, sizeof b.lens);
    return b;
}

/*
 * The leaf-pair entry that serves key, found the way hint_zloc_land finds it, but with where it is, so
 * that it can be rewritten. A key is projected at each table with the lens that table uses: as a key
 * (zloc_proj_side), or as the start of a leaf (fence: zloc_start_lens).
 *
 *     top table     | ... | parent_bucket | ... |       parent: the table whose entry points to tab
 *                                |                       (NULL when tab is the top table)
 *                                v
 *     tab           | below | ... | bucket | ... |      bucket: the entry; start: where its bucket starts;
 *                                                       proj: the key's projection in tab; lens: tab's
 *                                                       above: the key is past tab's last bucket
 *
 * Returns 0 if there is none: outside the top table, or below a sub-table's base or prefix (its `below`
 * entry is not maintained).
 */
typedef struct {
    zloc_tab_t        *tab;
    uint64_t           bucket, start, proj;
    const zloc_lens_t *lens;
    zloc_tab_t        *parent;
    uint64_t           parent_bucket;
    const zloc_lens_t *parent_lens;
    int                above;
} zloc_where_t;

/* key's projection under lens: as a key, or as a leaf's start; *side as zloc_proj_side */
static inline uint64_t where_proj(const zloc_lens_t *lens, sp_key_t key, int fence, int *side)
{
    uint64_t p = zloc_proj_side(lens, key, side);
    if (fence && !(!*side && sp_key_proj_exact(key, lens->offset)) && p != UINT64_MAX) p++;   /* as zloc_start_lens */
    return p;
}

static inline int locate(zloc_tab_t *top, sp_key_t key, int fence, zloc_where_t *at)
{
    zloc_tab_t        *tab  = top;
    const zloc_lens_t *lens = zloc_lens(top);
    int                side;
    uint64_t           proj = where_proj(lens, key, fence, &side);
    if (side || proj < tab->base) return 0;
    uint64_t bucket = (proj - tab->base) >> tab->shift;
    if (bucket >= tab->nbuckets) return 0;
    at->parent = NULL;
    at->above = 0;
    for (;;) {
        uint64_t entry = SP_RD_ACQ(tab->entry[bucket]);
        if (!hent_is_sub(entry)) {
            at->tab = tab;
            at->bucket = bucket;
            at->start = zloc_bucket_start(tab, bucket);
            at->proj = proj;
            at->lens = lens;
            return 1;
        }
        zloc_tab_t *sub = hent_sub_ptr(entry);
        const zloc_lens_t *sub_lens = zloc_tab_lens(sub, lens);
        side = 0;
        if (sub_lens != lens) proj = where_proj(sub_lens, key, fence, &side);
        if (side < 0 || (!side && proj < sub->base)) return 0;
        at->parent = tab;
        at->parent_bucket = bucket;
        at->parent_lens = lens;
        tab = sub;
        lens = sub_lens;
        bucket = side > 0 ? tab->nbuckets : (proj - tab->base) >> tab->shift;
        at->above = bucket >= tab->nbuckets;
        if (at->above) bucket = tab->nbuckets - 1;
    }
}

/* tab.c */
int  zloc_push(void ***items, size_t *count, size_t *cap, void *item);
void zloc_retire_alone(zloc_tab_t *tab);   /* the array alone: its sub-tables live on elsewhere */
void zloc_retire_tree(zloc_tab_t *tab);    /* with every sub-table below it */

/* build.c */
int         build_add(zloc_build_t *build, node_t *leaf, uint64_t lo_proj);
zloc_tab_t *build_table(zloc_build_t *build, uint64_t base, uint64_t last, size_t count, node_t *below, unsigned depth,
                        size_t from, size_t to);
int         build_step(zloc_build_t *build, long *budget);
void        build_drop(zloc_build_t *build, int keep_tables);

/* fit.c */
void zloc_fit_whole(hint_zloc_t *z);                                            /* start a fit of the whole tree as the relay */
void zloc_fit_bucket(hint_zloc_t *z, struct sp *t, zloc_bucket_t target, int big);   /* deepen / refit: at once, or as the relay */
int  zloc_fit_running(const hint_zloc_t *z, const zloc_bucket_t *target);       /* the relay is fitting that bucket */
int  zloc_fit_step(hint_zloc_t *z, zloc_relay_t *relay, struct sp *t, long budget);
void zloc_relay_drop(zloc_relay_t *relay);

/* copy.c */
void zloc_copy_start(hint_zloc_t *z, zloc_tab_t *top, int seek);
void zloc_copy_step(hint_zloc_t *z, struct sp *t, long budget);

#endif
