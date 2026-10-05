/*
 * copy.c -- the copy relay: keys above the top table get a top table with twice the buckets of the same
 * width, the old entries copied, sub-tables moved over (the old array alone goes through EBR), the new
 * buckets empty until repairs fill them. A range that keeps moving up (a sliding window) leaves a
 * skeleton of empty leaves below (the tree keeps the first leaf of every parent): so the relay first walks
 * up from the lowest bucket reading the leaf each entry names (sp_node_read: its key count; where keys live
 * at the low end, one read) and drops the buckets up to the first whose leaf holds keys; then the rest gets
 * a quarter more instead of twice. Sub-tables move, so deepen and refit wait for it. A top table that
 * already has 4 times the buckets the leaves call for (keys that leap over voids) gets a fit relay instead.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/* a leaf this entry of bucket [s, end) names holds keys there (a sub-table: some did when it was fitted). A node
   that died and was used again elsewhere does not count: it must still overlap the bucket. */
static int holds_keys(struct sp *t, const zloc_tab_t *top, uint64_t e, uint64_t s, uint64_t end)
{
    hint_node_t n;
    if (hent_is_sub(e)) return 1;
    node_t *c[2] = {node_from_index(hent_e_leaf(e)), node_from_index(hent_e_next(e))};
    for (int i = 0; i < 2; i++)
        if (c[i] && sp_node_read(t, c[i], &n) && n.level == 0 && n.num && zloc_proj(top, n.lo) < end &&
            (!n.next || zloc_proj(top, n.hi) > s) && zloc_proj(top, n.last) >= s)
            return 1;
    return 0;
}

/* the new top table: header and lens as src, base moved up past the skipped buckets; entries left to fill */
static int copy_dst(zloc_relay_t *r)
{
    zloc_copy_t *C = &r->copy;
    zloc_tab_t *src = r->src;
    zloc_tab_t *d = aligned_alloc(SP_CACHE_LINE, tab_bytes(C->nb, 0));
    if (!d) return 0;
    HINT_TOUCH_RANGE(d, sizeof *d);
    memcpy(d, src, sizeof *d);
    d->base = zloc_bucket_start(src, C->skip);
    d->nb = C->nb;
    memcpy((zloc_lens_t *)zloc_lens(d), zloc_lens(src), sizeof(zloc_lens_t));
    d->bad = 0;
    C->dst = d;
    return 1;
}

/* the top table gets twice the buckets (seek: after dropping the empty ones at its low end) */
void zloc_copy_start(hint_zloc_t *h, zloc_tab_t *top, int seek)
{
    zloc_relay_t *r = &h->relay;
    if (2 * top->nb > ((uint64_t)1 << 28)) return;
    memset(r, 0, sizeof *r);
    r->kind = ZLOC_COPY;
    r->src = top;
    r->copy.seeking = seek;
    r->copy.nb = 2 * top->nb;
    if (!seek && !copy_dst(r)) { memset(r, 0, sizeof *r); return; }
    SP_WR(h->duty, 1);
}

/*
 * Seeking: skip the buckets at the low end whose leaves hold no keys (a leaf read, a cache miss or two, costs
 * 64 units), then size dst: what is left and a quarter to grow into (as a fit), or twice src if nothing was
 * skipped. 1 when done, 0 if there is more, -1 out of memory.
 */
static int copy_seek(zloc_relay_t *r, struct sp *t, long *budget)
{
    zloc_copy_t *C = &r->copy;
    zloc_tab_t *src = r->src;
    uint64_t stop = src->nb - 1;                            /* keep at least the last bucket (the keys arrive above it) */
    for (; C->skip < stop && *budget > 0; C->skip++, *budget -= 64) {
        uint64_t s = zloc_bucket_start(src, C->skip);
        if (holds_keys(t, src, SP_RD_ACQ(src->e[C->skip]), s, bucket_end(s, src->shift))) break;
    }
    if (*budget <= 0 && C->skip < stop) return 0;
    if (C->skip) C->skip--;                                 /* the keys of that leaf may start in the bucket below */
    C->seeking = 0;
    C->nb = C->skip ? (src->nb - C->skip) + (src->nb - C->skip) / 4 + 1 : 2 * src->nb;
    return copy_dst(r) ? 1 : -1;
}

/* a share of the copy relay: seek, collect the dropped buckets' sub-tables (1 unit each), copy entries (1 each), publish */
void zloc_copy_step(hint_zloc_t *h, struct sp *t, long budget)
{
    zloc_relay_t *r = &h->relay;
    zloc_copy_t *C = &r->copy;
    zloc_tab_t *src = r->src;
    if (C->seeking) {
        int rc = copy_seek(r, t, &budget);
        if (rc < 0) { hint_zloc_relay_abandon(h); return; }
        if (!rc) return;
    }
    for (; C->dropped < C->skip && budget > 0; C->dropped++, budget--) {
        uint64_t e = SP_RD_ACQ(src->e[C->dropped]);
        if (hent_is_sub(e) && zloc_push(&C->trees, &C->ntrees, &C->cap_trees, hent_sub_ptr(e))) { hint_zloc_relay_abandon(h); return; }
    }
    zloc_tab_t *dst = C->dst;
    uint64_t share = (uint64_t)(budget > 0 ? budget : 0);
    uint64_t upto = dst->nb - C->filled < share ? dst->nb : C->filled + share;
    HINT_TOUCH_RANGE(&dst->e[C->filled], (upto - C->filled) * sizeof(uint64_t));
    for (; C->filled < upto; C->filled++) {                 /* the same bucket: entries and sub-tables move as they are */
        uint64_t i = C->skip + C->filled;
        dst->e[C->filled] = i < src->nb ? SP_RD_ACQ(src->e[i]) : 0;
    }
    if (C->filled < dst->nb || C->dropped < C->skip) return;

    zloc_tab_t *exp = src;
    if (!__atomic_compare_exchange_n(&h->cur, &exp, dst, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { hint_zloc_relay_abandon(h); return; }
    /* readers that still hold src go on through it; the sub-tables it shares with dst outlive it */
    zloc_retire_alone(src);
    for (size_t i = 0; i < C->ntrees; i++) zloc_retire_tree(C->trees[i]);
    __atomic_fetch_add(&h->relays, 1, __ATOMIC_RELAXED);
    C->dst = NULL;                                          /* published */
    hint_zloc_relay_abandon(h);
}
