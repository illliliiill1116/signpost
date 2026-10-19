/*
 * copy.c -- the copy relay: keys above the top table get a top table with more buckets of the same width.
 *
 *     src (the top table)     | b0 | b1 | b2 | b3 | b4 | b5 | b6 | b7 |   keys arrive above b7
 *                               dropped: no keys    kept
 *                             |<---- skip ---->|
 *     dst (the new one)                       | b3 | b4 | b5 | b6 | b7 | new | new | new |
 *                                               copied as they are      empty until repairs fill them
 *
 * The old entries are copied and sub-tables move over as they are (the old array alone goes through EBR).
 * A range that keeps moving up (a sliding window) leaves a skeleton of empty leaves below (the tree keeps
 * the first leaf of every parent): so the relay first walks up from the lowest bucket reading the leaf
 * each entry names (sp_node_read: its key count; where keys live at the low end, one read) and drops the
 * buckets up to the first whose leaf holds keys; then the rest gets a quarter more instead of twice the
 * buckets. Sub-tables move, so deepen and refit wait for it. A top table that already has 4 times the
 * buckets the leaves call for (keys that leap over voids) gets a fit relay instead (feedback.c).
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/* a leaf this entry of bucket [start, end) names holds keys there (a sub-table: some did when it was fitted).
   A node that died and was used again elsewhere does not count: it must still overlap the bucket. */
static int holds_keys(struct sp *t, const zloc_tab_t *top, uint64_t entry, uint64_t start, uint64_t end)
{
    hint_node_t leaf;
    if (hent_is_sub(entry)) return 1;
    node_t *named[2] = {node_from_index(hent_leaf(entry)), node_from_index(hent_next(entry))};
    for (int i = 0; i < 2; i++)
        if (named[i] && sp_node_read(t, named[i], &leaf) && leaf.level == 0 && leaf.num &&
            zloc_proj(top, leaf.lo) < end &&                           /* it overlaps the bucket ... */
            (!leaf.next || zloc_proj(top, leaf.hi) > start) &&
            zloc_proj(top, leaf.last) >= start)                        /* ... and keys of the bucket are in it */
            return 1;
    return 0;
}

/* the new top table: header and lens as src, base moved up past the skipped buckets; entries left to fill */
static int copy_dst(zloc_relay_t *relay)
{
    zloc_copy_t *copy = &relay->copy;
    zloc_tab_t  *src  = relay->src;
    zloc_tab_t  *dst  = aligned_alloc(SP_CACHE_LINE, tab_bytes(copy->nbuckets, 0));
    if (!dst) return 0;
    HINT_TOUCH_RANGE(dst, sizeof *dst);
    memcpy(dst, src, sizeof *dst);
    dst->base     = zloc_bucket_start(src, copy->skip);
    dst->nbuckets = copy->nbuckets;
    memcpy((zloc_lens_t *)zloc_lens(dst), zloc_lens(src), sizeof(zloc_lens_t));
    dst->bad_landings = 0;
    copy->dst = dst;
    return 1;
}

/* the top table gets twice the buckets (seek: after dropping the empty ones at its low end) */
void zloc_copy_start(hint_zloc_t *z, zloc_tab_t *top, int seek)
{
    zloc_relay_t *relay = &z->relay;
    if (2 * top->nbuckets > ((uint64_t)1 << 28)) return;
    memset(relay, 0, sizeof *relay);
    relay->kind          = ZLOC_COPY;
    relay->src           = top;
    relay->copy.seeking  = seek;
    relay->copy.nbuckets = 2 * top->nbuckets;
    if (!seek && !copy_dst(relay)) { memset(relay, 0, sizeof *relay); return; }
    SP_WR(z->duty, 1);
}

/*
 * Seeking: skip the buckets at the low end whose leaves hold no keys (a leaf read, a cache miss or two,
 * costs 64 units), then size dst: what is left and a quarter to grow into (as a fit), or twice src if
 * nothing was skipped. 1 when done, 0 if there is more, -1 out of memory.
 */
static int copy_seek(zloc_relay_t *relay, struct sp *t, long *budget)
{
    zloc_copy_t *copy = &relay->copy;
    zloc_tab_t  *src  = relay->src;
    uint64_t     stop = src->nbuckets - 1;                  /* keep at least the last bucket (the keys arrive above it) */
    for (; copy->skip < stop && *budget > 0; copy->skip++, *budget -= 64) {
        uint64_t start = zloc_bucket_start(src, copy->skip);
        if (holds_keys(t, src, SP_RD_ACQ(src->entry[copy->skip]), start, bucket_end(start, src->shift))) break;
    }
    if (*budget <= 0 && copy->skip < stop) return 0;
    if (copy->skip) copy->skip--;                           /* the keys of that leaf may start in the bucket below */
    copy->seeking = 0;
    uint64_t kept = src->nbuckets - copy->skip;
    copy->nbuckets = copy->skip ? kept + kept / 4 + 1 : 2 * src->nbuckets;
    return copy_dst(relay) ? 1 : -1;
}

/* a share of the copy relay: seek, collect the dropped buckets' sub-tables and segments (1 unit each), copy entries (1 each), publish */
void zloc_copy_step(hint_zloc_t *z, struct sp *t, long budget)
{
    zloc_relay_t *relay = &z->relay;
    zloc_copy_t  *copy  = &relay->copy;
    zloc_tab_t   *src   = relay->src;
    if (copy->seeking) {
        int rc = copy_seek(relay, t, &budget);
        if (rc < 0) { hint_zloc_relay_abandon(z); return; }
        if (!rc) return;
    }
    for (; copy->dropped_to < copy->skip && budget > 0; copy->dropped_to++, budget--) {   /* the dropped buckets' pointers go */
        uint64_t entry = SP_RD_ACQ(src->entry[copy->dropped_to]);
        if (hent_is_sub(entry) && zloc_push_word(&copy->dropped, &copy->ndropped, &copy->cap_dropped, entry)) {
            hint_zloc_relay_abandon(z);
            return;
        }
    }
    zloc_tab_t *dst   = copy->dst;
    uint64_t    share = (uint64_t)(budget > 0 ? budget : 0);
    uint64_t    upto  = dst->nbuckets - copy->filled < share ? dst->nbuckets : copy->filled + share;
    HINT_TOUCH_RANGE(&dst->entry[copy->filled], (upto - copy->filled) * sizeof(uint64_t));
    for (; copy->filled < upto; copy->filled++) {           /* the same bucket: entries, sub-tables and segments move as they are */
        uint64_t from = copy->skip + copy->filled;
        dst->entry[copy->filled] = from < src->nbuckets ? SP_RD_ACQ(src->entry[from]) : 0;
    }
    if (copy->filled < dst->nbuckets || copy->dropped_to < copy->skip) return;

    zloc_tab_t *expected = src;
    if (!__atomic_compare_exchange_n(&z->top, &expected, dst, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        hint_zloc_relay_abandon(z);
        return;
    }
    /* readers that still hold src go on through it; the sub-tables and segments it shares with dst outlive it */
    zloc_retire_alone(src);
    for (size_t i = 0; i < copy->ndropped; i++) zloc_retire_entry(copy->dropped[i]);
    __atomic_fetch_add(&z->relays, 1, __ATOMIC_RELAXED);
    copy->dst = NULL;                                       /* published */
    hint_zloc_relay_abandon(z);
}
