/*
 * build.c -- tables fitted to a list of fences (the leaves of a range, in order), built a bucket at a time
 * with an explicit stack, sub-tables as they come: a bucket with SP_ZLOC_T or more fences inside gets a
 * table of its own, unless leaves in it share a start (dup): no table can tell those apart, and the bucket
 * waits as a leaf pair for a fit of its own that makes it a segment (seg.h; feedback.c, deepen). Private
 * until the fit relay publishes the root (fit.c).
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

void build_drop(zloc_build_t *build, int keep_tables)
{
    if (!keep_tables) for (size_t i = 0; i < build->nmade; i++) free(build->made[i]);   /* alone: unfilled entries are garbage */
    free(build->made);
    free(build->fences);
    free(build->fence_proj);
    free(build->dup);
    free(build->key_bytes);
    free(build->key_off);
    free(build->key_len);
    memset(build, 0, sizeof *build);
}

/* the arrays of a build, room for `cap` fences (fences, projections, dup flags, and the keys' places if kept); -1 out of memory */
int build_reserve(zloc_build_t *build, size_t cap)
{
    if (cap <= build->cap) return 0;
    hint_fence_t *fences = realloc(build->fences, cap * sizeof *fences);
    if (fences) build->fences = fences;
    uint64_t *proj = realloc(build->fence_proj, cap * sizeof *proj);
    if (proj) build->fence_proj = proj;
    uint8_t *dup = realloc(build->dup, cap);
    if (dup) build->dup = dup;
    if (!fences || !proj || !dup) return -1;
    if (build->keys) {
        uint32_t *off = realloc(build->key_off, cap * sizeof *off);
        if (off) build->key_off = off;
        uint8_t *len = realloc(build->key_len, cap);
        if (len) build->key_len = len;
        if (!off || !len) return -1;
    }
    build->cap = cap;
    return 0;
}

/* lo's bytes at the end of the build's key bytes, where *off and *len say; -1 out of memory */
int build_copy_key(zloc_build_t *build, sp_key_t lo, uint32_t *off, uint32_t *len)
{
    size_t n = sp_key_len(lo);
    if (build->key_used + n > build->key_cap) {
        size_t grown = build->key_cap ? 2 * build->key_cap : 4096;
        while (grown < build->key_used + n) grown *= 2;
        uint8_t *bytes = realloc(build->key_bytes, grown);
        if (!bytes) return -1;
        build->key_bytes = bytes;
        build->key_cap   = grown;
    }
    sp_key_bytes(lo, 0, build->key_bytes + build->key_used, n);
    *off = (uint32_t)build->key_used;
    *len = (uint32_t)n;
    build->key_used += n;
    return 0;
}

/* fence i's lo, as kept (a build with keys, i >= 1) */
sp_key_t build_key(const zloc_build_t *build, size_t i)
{
    return sp_key_from_bytes(build->key_bytes + build->key_off[i], build->key_len[i]);
}

/*
 * Append a fence: `leaf`, which starts at projected key lo_proj; its lo is kept only by a build with keys
 * (a bucket's fit, for a segment: copies of key bytes, never the tree's own key handles).
 */
int build_add(zloc_build_t *build, node_t *leaf, uint64_t lo_proj, sp_key_t lo)
{
    if (build->count == build->cap && build_reserve(build, build->cap ? 2 * build->cap : 256)) return -1;
    size_t i = build->count;
    if (build->keys) {
        uint32_t off = 0, len = 0;
        if (build_copy_key(build, lo, &off, &len)) return -1;
        build->key_off[i] = off;
        build->key_len[i] = (uint8_t)len;
    }
    build->fences[i]     = (hint_fence_t){.lo = SP_KEY_MIN, .leaf = leaf};
    build->fence_proj[i] = lo_proj;
    build->dup[i]        = 0;
    build->count++;
    return 0;
}

/* a leaf in the bucket [start, end) starts where the fence before it does: fences [from, to) are its candidates */
static int has_dup(const zloc_build_t *build, uint64_t start, size_t from, size_t to)
{
    for (size_t i = from; i < to; i++)
        if (build->dup[i] && build->fence_proj[i] >= start) return 1;
    return 0;
}

/*
 * The first fence in [from, to) that starts above x (strict), or at or above x. Buckets are filled left
 * to right, so the answer is usually a few fences past `from`: gallop from there (steps 1, 2, 4, ...),
 * then binary search the last step.
 */
static size_t gallop(const zloc_build_t *build, uint64_t x, size_t from, size_t to, int strict)
{
    const uint64_t *proj = build->fence_proj;
    size_t step = 1, lo = from;
    while (lo + step < to && (strict ? proj[lo + step] <= x : proj[lo + step] < x)) { lo += step; step *= 2; }
    size_t hi = lo + step < to ? lo + step + 1 : to;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (strict ? proj[mid] <= x : proj[mid] < x) lo = mid + 1;
        else                                         hi = mid;
    }
    return lo;
}

/*
 * A table over the projected keys [base, last] (inclusive) for `count` leaf starts, its `below` entry
 * naming leaf `below`; its fences are among [from, to), fence `from` starting at or below base.
 * Allocated and pushed on the stack, not filled (build_step fills it). A sub-table starts one below its
 * first fence (base, which lies strictly inside the parent's bucket): a run of leaves whose lo share one
 * projection starts one past it (tab.h, zloc_start), but its keys land at it, and below the base they
 * would get `below`, the leaf before the run.
 *
 * Geometry: SP_ZLOC_BPL buckets per leaf start, at least 8, rounded up to a power of two; the width
 * 2^shift is what spreads [base, last] over that many. Then the bucket count is what the width needs
 * (fewer when the span is not a power of two), at most 2^28.
 */
zloc_tab_t *build_table(zloc_build_t *build, uint64_t base, uint64_t last, size_t count, node_t *below, unsigned depth,
                        size_t from, size_t to)
{
    if (depth) base--;
    uint64_t span     = last - base + 1;                    /* 0: the whole 2^64 */
    uint64_t want     = (uint64_t)1 << ceil_log2(count * SP_ZLOC_BPL < 8 ? 8 : (uint64_t)count * SP_ZLOC_BPL);
    unsigned lg_span  = span ? ceil_log2(span) : 64, lg_want = ceil_log2(want);
    unsigned shift    = lg_span > lg_want ? lg_span - lg_want : 0;
    while (((span - 1) >> shift) + 1 > ((uint64_t)1 << 28)) shift++;
    uint64_t nbuckets = ((span - 1) >> shift) + 1;          /* ceil(span / 2^shift) */

    zloc_tab_t *tab = aligned_alloc(SP_CACHE_LINE, tab_bytes(nbuckets, depth));
    if (!tab) return NULL;
    if (zloc_push(&build->made, &build->nmade, &build->cap_made, tab)) { free(tab); return NULL; }
    HINT_TOUCH_RANGE(tab, sizeof *tab);
    tab->base         = base;
    tab->nbuckets     = nbuckets;
    tab->shift        = shift;
    tab->depth        = (uint16_t)depth;
    tab->unit         = (uint16_t)hent_unit_shift(shift);
    tab->bad_landings = 0;
    tab->lens_off     = depth ? 0 : build->lens->offset;
    if (!depth) memcpy((zloc_lens_t *)zloc_lens(tab), build->lens, sizeof *build->lens);
    tab->below        = hent_make(base, shift, node_number(below), 0, 0);
    build->stack[build->nframes++] = (zloc_frame_t){.tab = tab, .bucket = 0, .from = from, .to = to};
    if (!build->root) build->root = tab;
    return tab;
}

/*
 * Fill buckets for about *budget units: 1 when every table is filled, 0 if there is more, -1 out of memory.
 *
 * A bucket [start, end) and the fences around it:
 *
 *     fences        ... F[first-1] |  F[first]  F[first+1] ... F[past-1]  |  F[past] ...
 *                       starts at  |  start strictly inside the bucket:   |  at or past end
 *                       or below   |  `inner` of them                     |
 *     bucket                     start                                   end
 *
 * F[first-1] holds the bucket's start: it is the entry's leaf. With fewer than SP_ZLOC_T inside, the entry
 * is a leaf pair (F[first-1], F[first]); with more, the bucket gets a sub-table fitted to
 * F[first] .. F[past-1], pushed on the stack and filled before the rest of this table.
 */
int build_step(zloc_build_t *build, long *budget)
{
    while (build->nframes && *budget > 0) {
        zloc_frame_t *frame = &build->stack[build->nframes - 1];
        zloc_tab_t   *tab   = frame->tab;
        if (frame->bucket == tab->nbuckets) { build->nframes--; continue; }
        uint64_t bucket = frame->bucket++;
        uint64_t start  = zloc_bucket_start(tab, bucket), end = bucket_end(start, tab->shift);

        size_t first = gallop(build, start, frame->from, frame->to, 1), past = gallop(build, end, first, frame->to, 0);
        if (first == 0) first = 1;                          /* (fence 0 starts at or below every bucket) */
        if (past < first) past = first;
        size_t inner = past - first;
        frame->from = past - 1;                             /* the next bucket starts at end: fence past-1 is at or below it */
        HINT_TOUCH(&tab->entry[bucket]);
        *budget -= 3;                                       /* a bucket: about 10 ns (two short searches, one entry) */

        const uint64_t *proj = build->fence_proj;
        if (inner >= SP_ZLOC_T && tab->depth < SP_ZLOC_MAXDEPTH && ZLOC_ON(SUBTABLES) && proj[past - 1] > proj[first] &&
            !(build->dups && ZLOC_ON(SEGMENT) && has_dup(build, start, first - 1, past))) {
            /* crowded: a table of its own, fitted to those fences; filled next (it is on top of the stack) */
            zloc_tab_t *sub = build_table(build, proj[first], proj[past - 1], inner, build->fences[first - 1].leaf,
                                          tab->depth + 1, first, past);
            uint64_t entry;
            if (!sub) return -1;
            if (!hent_make_sub(sub, &entry)) { fprintf(stderr, "signpost: zloc table address does not fit an entry\n"); abort(); }
            tab->entry[bucket] = entry;
            *budget -= 4;
        } else {
            node_t *next = inner ? build->fences[first].leaf : NULL;
            tab->entry[bucket] = hent_make(start, tab->shift, node_number(build->fences[first - 1].leaf), node_number(next),
                                           inner ? proj[first] : 0);
        }
    }
    return build->nframes == 0;
}
