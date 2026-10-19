/* internal.h -- what the zloc files share: small helpers, locating an entry, and the calls between files */
#ifndef SP_HINT_ZLOC_INTERNAL_H
#define SP_HINT_ZLOC_INTERNAL_H

#include "hint/models/zloc/zloc.h"

static inline unsigned ceil_log2(uint64_t x) { return x <= 1 ? 0 : 64 - (unsigned)__builtin_clzll(x - 1); }

/* bytes of a table of nbuckets buckets, rounded to whole cache lines; a top table (depth 0) has its lens after the entries */
static inline size_t tab_bytes(uint64_t nbuckets, unsigned depth)
{
    size_t bytes = sizeof(zloc_tab_t) + nbuckets * sizeof(uint64_t) + (depth ? 0 : sizeof(zloc_lens_t));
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

/* bucket `bucket` of tab, as a fit's target (old_entry: its entry if a sub-table, else 0) */
static inline zloc_bucket_t bucket_of(const zloc_tab_t *tab, uint64_t bucket, uint64_t old_entry)
{
    uint64_t start = zloc_bucket_start(tab, bucket);
    return (zloc_bucket_t){.start = start, .end = bucket_end(start, tab->shift), .depth = tab->depth, .shift = tab->shift,
                           .old_entry = old_entry};
}

/*
 * The entry that serves projected key key_proj (a leaf pair, or a segment: it is not gone into), found the
 * way hint_zloc_land finds it, but with where it is, so that it can be rewritten:
 *
 *     top table     | ... | parent_bucket | ... |       parent: the table whose entry points to tab
 *                                |                       (NULL when tab is the top table)
 *                                v
 *     tab           | below | ... | bucket | ... |      bucket: the entry; start: where its bucket starts
 *                                                       above: key_proj is past tab's last bucket
 *
 * Returns 0 if there is none: outside the top table, or below a sub-table's base (its `below` entry is
 * not maintained).
 */
typedef struct {
    zloc_tab_t *tab;
    uint64_t    bucket, start;
    zloc_tab_t *parent;
    uint64_t    parent_bucket;
    int         above;
} zloc_where_t;

static inline int locate(zloc_tab_t *top, uint64_t key_proj, zloc_where_t *at)
{
    zloc_tab_t *tab = top;
    if (key_proj < tab->base) return 0;
    uint64_t bucket = (key_proj - tab->base) >> tab->shift;
    if (bucket >= tab->nbuckets) return 0;
    at->parent = NULL;
    at->above = 0;
    for (;;) {
        uint64_t entry = SP_RD_ACQ(tab->entry[bucket]);
        if (!hent_is_sub(entry) || hent_is_seg(entry)) {
            at->tab = tab;
            at->bucket = bucket;
            at->start = zloc_bucket_start(tab, bucket);
            return 1;
        }
        zloc_tab_t *sub = hent_sub_ptr(entry);
        if (key_proj < sub->base) return 0;
        at->parent = tab;
        at->parent_bucket = bucket;
        tab = sub;
        bucket = (key_proj - tab->base) >> tab->shift;
        at->above = bucket >= tab->nbuckets;
        if (at->above) bucket = tab->nbuckets - 1;
    }
}

/* tab.c */
int  zloc_push(void ***items, size_t *count, size_t *cap, void *item);
int  zloc_push_word(uint64_t **items, size_t *count, size_t *cap, uint64_t item);
void zloc_retire_alone(zloc_tab_t *tab);   /* the array alone: its sub-tables and segments live on elsewhere */
void zloc_retire_tree(zloc_tab_t *tab);    /* with every sub-table and segment below it */
void zloc_retire_entry(uint64_t entry);    /* what a pointer entry points to (a sub-table with everything below it, or a segment) */

/* lens.c */
void     zloc_lens_probe(struct sp *t, zloc_lens_t *lens);   /* a whole-tree fit's lens, from the smallest and largest key */
int      zloc_lens_eq(const zloc_lens_t *a, const zloc_lens_t *b);
sp_key_t zloc_lens_key(const zloc_lens_t *lens, uint64_t proj, uint8_t buf[SP_KEY_MAX_LEN]);          /* the smallest key projecting to proj */
sp_key_t zloc_lens_bucket_key(const zloc_lens_t *lens, uint64_t start, uint8_t buf[SP_KEY_MAX_LEN]);  /* the smallest key of the bucket at start */

/* seg.c, seg_edit.c */
zloc_seg_t *zloc_seg_build(const zloc_build_t *build, sp_key_t first);   /* from a bucket fit's fences and keys; first: route key 0 */
void        zloc_seg_free(void *seg);
int         zloc_seg_insert(zloc_seg_t *seg, node_t *left, node_t *right, sp_key_t lo);   /* events: (lo, right) after left's slot */
void        zloc_seg_redirect(zloc_seg_t *seg, node_t *from, node_t *to, sp_key_t lo, sp_key_t hi);   /* events: from's slots in [lo, hi) name to */
void        zloc_seg_hold(zloc_seg_t *seg, uint32_t owner);                              /* events: slot 0 names leaf number owner */

/* build.c */
int         build_add(zloc_build_t *build, node_t *leaf, uint64_t lo_proj, sp_key_t lo);
int         build_reserve(zloc_build_t *build, size_t cap);
int         build_copy_key(zloc_build_t *build, sp_key_t lo, uint32_t *off, uint32_t *len);
sp_key_t    build_key(const zloc_build_t *build, size_t i);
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
