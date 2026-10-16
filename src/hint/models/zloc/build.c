/*
 * build.c -- tables fitted to a list of fences (the leaves of a range, in order), built a bucket at a time
 * with an explicit stack, sub-tables as they come: a bucket with SP_ZLOC_T or more fences inside gets a
 * table of its own. Private until the fit relay publishes the root (fit.c).
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

void build_drop(zloc_build_t *bd, int keep_tables)
{
    if (!keep_tables) for (size_t i = 0; i < bd->nmade; i++) free(bd->made[i]);   /* alone: unfilled entries are garbage */
    free(bd->made);
    free(bd->fences);
    free(bd->fproj);
    memset(bd, 0, sizeof *bd);
}

/* append a fence: `leaf`, starting at projected key lp */
int build_add(zloc_build_t *bd, node_t *leaf, uint64_t lp)
{
    if (bd->count == bd->cap) {
        size_t c = bd->cap ? 2 * bd->cap : 256;
        hint_fence_t *f = realloc(bd->fences, c * sizeof *f);
        if (f) bd->fences = f;
        uint64_t *fp = realloc(bd->fproj, c * sizeof *fp);
        if (fp) bd->fproj = fp;
        if (!f || !fp) return -1;
        bd->cap = c;
    }
    bd->fences[bd->count] = (hint_fence_t){.lo = SP_KEY_MIN, .leaf = leaf};   /* only the leaf is kept: state holds no keys */
    bd->fproj[bd->count++] = lp;
    return 0;
}

/*
 * The first fence in [lo, hi) that starts above x (strict), or at or above x. Buckets are filled left
 * to right, so the answer is usually a few fences past lo: gallop from lo, then search the last stretch.
 */
static size_t gallop(const zloc_build_t *bd, uint64_t x, size_t lo, size_t hi, int strict)
{
    const uint64_t *fp = bd->fproj;
    size_t step = 1, start = lo;
    while (start + step < hi && (strict ? fp[start + step] <= x : fp[start + step] < x)) { start += step; step *= 2; }
    size_t end = start + step < hi ? start + step + 1 : hi;
    while (start < end) {
        size_t m = start + (end - start) / 2;
        if (strict ? fp[m] <= x : fp[m] < x) start = m + 1; else end = m;
    }
    return start;
}

/*
 * A table over the projected keys [base, last] (inclusive) for `count` leaf starts, pre entry `pre`; its
 * fences are among [lo, hi), fence lo starting at or below base. Allocated and pushed, not filled
 * (build_step fills it).
 */
zloc_tab_t *build_table(zloc_build_t *bd, uint64_t base, uint64_t last, size_t count, node_t *pre, unsigned depth, size_t lo, size_t hi)
{
    /* SP_ZLOC_BPL buckets per leaf start, rounded up to a power of two; the span decides the width */
    uint64_t span = last - base + 1;
    uint64_t want = (uint64_t)1 << ceil_log2(count * SP_ZLOC_BPL < 8 ? 8 : (uint64_t)count * SP_ZLOC_BPL);
    unsigned lg_span = span ? ceil_log2(span) : 64, lg_want = ceil_log2(want);
    unsigned shift = lg_span > lg_want ? lg_span - lg_want : 0;
    while (((span - 1) >> shift) + 1 > ((uint64_t)1 << 28)) shift++;
    uint64_t nb = ((span - 1) >> shift) + 1;

    zloc_tab_t *tab = aligned_alloc(SP_CACHE_LINE, tab_bytes(nb, depth));
    if (!tab) return NULL;
    if (zloc_push(&bd->made, &bd->nmade, &bd->cap_made, tab)) { free(tab); return NULL; }
    HINT_TOUCH_RANGE(tab, sizeof *tab);
    tab->base  = base;
    tab->nb    = nb;
    tab->shift = shift;
    tab->depth = depth;
    tab->bad   = 0;
    tab->off   = depth ? 0 : bd->lens->off;
    if (!depth) memcpy((zloc_lens_t *)zloc_lens(tab), bd->lens, sizeof *bd->lens);
    tab->pre   = hent_make(base, shift, idx_of(pre), 0, 0);
    bd->stack[bd->depth++] = (zloc_frame_t){.tab = tab, .bucket = 0, .from = lo, .to = hi};
    if (!bd->root) bd->root = tab;
    return tab;
}

/* fill buckets for about *budget units; 1 when every table is filled, 0 if there is more, -1 out of memory */
int build_step(zloc_build_t *bd, long *budget)
{
    while (bd->depth && *budget > 0) {
        zloc_frame_t *F = &bd->stack[bd->depth - 1];
        zloc_tab_t *tab = F->tab;
        if (F->bucket == tab->nb) { bd->depth--; continue; }
        uint64_t bk = F->bucket++;
        uint64_t s = zloc_bucket_start(tab, bk), end = bucket_end(s, tab->shift);

        /* the fences that start strictly inside (s, end): first .. past-1; the one before first holds s */
        size_t first = gallop(bd, s, F->from, F->to, 1), past = gallop(bd, end, first, F->to, 0);
        if (first == 0) first = 1;                          /* (fence 0 starts at or below every bucket) */
        if (past < first) past = first;
        size_t inner = past - first;
        F->from = past - 1;                                 /* the next bucket starts at end: fence past-1 is at or below it */
        HINT_TOUCH(&tab->e[bk]);
        *budget -= 3;                                       /* a bucket: about 10 ns (two short searches, one entry) */

        if (inner >= SP_ZLOC_T && tab->depth < SP_ZLOC_MAXDEPTH && ZLOC_ON(SUBTABLES) && bd->fproj[past - 1] > bd->fproj[first]) {
            /* crowded: a table of its own, fitted to those fences; filled next (it is on top of the stack) */
            zloc_tab_t *sub = build_table(bd, bd->fproj[first], bd->fproj[past - 1], inner, bd->fences[first - 1].leaf,
                                          tab->depth + 1, first, past);
            uint64_t e;
            if (!sub) return -1;
            if (!hent_make_sub(sub, &e)) { fprintf(stderr, "signpost: zloc table address does not fit an entry\n"); abort(); }
            tab->e[bk] = e;
            *budget -= 4;
        } else {
            node_t *next = inner ? bd->fences[first].leaf : NULL;
            tab->e[bk] = hent_make(s, tab->shift, idx_of(bd->fences[first - 1].leaf), idx_of(next), inner ? bd->fproj[first] : 0);
        }
    }
    return bd->depth == 0;
}
