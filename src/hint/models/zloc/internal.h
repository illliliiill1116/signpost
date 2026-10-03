/* internal.h -- what the zloc files share: small helpers, locating an entry, and the calls between files */
#ifndef SP_HINT_ZLOC_INTERNAL_H
#define SP_HINT_ZLOC_INTERNAL_H

#include "hint/models/zloc/zloc.h"

static inline unsigned ceil_log2(uint64_t x) { return x <= 1 ? 0 : 64 - (unsigned)__builtin_clzll(x - 1); }
static inline size_t tab_bytes(uint64_t nb, unsigned depth)   /* a top table (depth 0) has its lens after the entries */
{
    size_t n = sizeof(zloc_tab_t) + nb * sizeof(uint64_t) + (depth ? 0 : sizeof(zloc_lens_t));
    return (n + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1);
}
static inline uint32_t idx_of(node_t *n) { return n ? node_index(n) : 0; }

static inline uint64_t bucket_end(uint64_t s, unsigned shift)
{
    return shift >= 63 || s + ((uint64_t)1 << shift) < s ? UINT64_MAX : s + ((uint64_t)1 << shift);
}

/*
 * The leaf-pair entry that serves projected key kp, the way hint_zloc_land finds it: the
 * deepest table is entered through sub-table pointers. Returns 0 if there is none (outside
 * the top table, or below a sub-table's base: its `pre` entry is not maintained).
 */
typedef struct {
    zloc_tab_t *tab;     /* the table whose leaf-pair entry serves the key */
    uint64_t    b, s;    /* its bucket and the bucket's start */
    zloc_tab_t *par;     /* the table whose entry points to `tab` (NULL: tab is the top table) */
    uint64_t    pb, ps;  /* that entry's bucket and start */
    int         above;   /* the key is above tab's fitted range (it got the last bucket) */
} where_t;

static inline int locate_at(zloc_tab_t *tab, uint64_t kp, where_t *w)
{
    if (kp < tab->base) return 0;
    uint64_t b = (kp - tab->base) >> tab->shift;
    if (b >= tab->nb) return 0;
    w->par = NULL;
    w->above = 0;
    for (;;) {
        uint64_t e = SP_RD_ACQ(tab->e[b]);
        if (!hent_is_sub(e)) {
            w->tab = tab; w->b = b; w->s = tab->base + (b << tab->shift);
            return 1;
        }
        zloc_tab_t *sub = hent_sub_ptr(e);
        if (kp < sub->base) return 0;
        w->par = tab; w->pb = b; w->ps = tab->base + (b << tab->shift);
        tab = sub;
        b = (kp - tab->base) >> tab->shift;
        w->above = b >= tab->nb;
        if (w->above) b = tab->nb - 1;
    }
}

static inline int locate(zloc_tab_t *tab, uint64_t kp, zloc_tab_t **ot, uint64_t *ob, uint64_t *os)
{
    where_t w;
    if (!locate_at(tab, kp, &w)) return 0;
    *ot = w.tab; *ob = w.b; *os = w.s;
    return 1;
}

/* tab.c */
int  zloc_push(void ***v, size_t *n, size_t *cap, void *p);
void zloc_retire_alone(zloc_tab_t *tab);   /* the array alone: its sub-tables live on elsewhere */
void zloc_retire_tree(zloc_tab_t *tab);    /* with every sub-table below it */

/* build.c */
void        zb_drop(zloc_build_t *b, int keep_tables);
int         zb_fence(zloc_build_t *b, node_t *leaf, uint64_t lp);
zloc_tab_t *zb_table(zloc_build_t *b, uint64_t base, uint64_t last, size_t count, node_t *pre, unsigned depth, size_t lo, size_t hi);
int         zb_step(zloc_build_t *b, long *budget);

/* fit.c */
void zloc_relay_drop(zloc_relay_t *r);
void zloc_fit_start(hint_zloc_t *h, int whole, uint64_t rs, uint64_t re, unsigned pd, unsigned psh, uint64_t was);
int  zloc_fit_target(const hint_zloc_t *h, uint64_t s, unsigned depth);
int  zloc_fit_step(hint_zloc_t *h, zloc_relay_t *r, struct sp *t, long budget);
void zloc_fit_bucket(hint_zloc_t *h, struct sp *t, uint64_t s, unsigned depth, unsigned shift, uint64_t was, int big);

/* copy.c */
void zloc_copy_start(hint_zloc_t *h, zloc_tab_t *top, int seek);
void zloc_copy_step(hint_zloc_t *h, struct sp *t, long budget);

#endif
