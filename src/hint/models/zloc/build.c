/*
 * build.c -- tables fitted to a list of fences (the leaves of a range, in order), built a bucket at a time
 * with an explicit stack, sub-tables as they come: a bucket with SP_ZLOC_T or more fences inside gets a
 * table of its own. Private until the fit relay publishes the root (fit.c).
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

void zb_drop(zloc_build_t *b, int keep_tables)
{
    if (!keep_tables) for (size_t i = 0; i < b->nmade; i++) free(b->made[i]);   /* alone: unfilled entries are garbage */
    free(b->made);
    free(b->f);
    free(b->fp);
    memset(b, 0, sizeof *b);
}

int zb_fence(zloc_build_t *b, node_t *leaf, uint64_t lp)
{
    if (b->n == b->cap) {
        size_t c = b->cap ? 2 * b->cap : 256;
        hint_fence_t *f = realloc(b->f, c * sizeof *f);
        if (f) b->f = f;
        uint64_t *fp = realloc(b->fp, c * sizeof *fp);
        if (fp) b->fp = fp;
        if (!f || !fp) return -1;
        b->cap = c;
    }
    b->f[b->n] = (hint_fence_t){.lo = SP_KEY_MIN, .leaf = leaf};   /* only the leaf is kept: state holds no keys */
    b->fp[b->n++] = lp;
    return 0;
}

/*
 * First fence in [lo, hi) that starts above x, and first that starts at or above x. Buckets are filled left
 * to right, so the answer is usually a few fences past lo: gallop from lo, then search the last stretch.
 */
static size_t zb_gallop(const zloc_build_t *b, uint64_t x, size_t lo, size_t hi, int strict)
{
    size_t step = 1, start = lo;
    while (start + step < hi && (strict ? b->fp[start + step] <= x : b->fp[start + step] < x)) { start += step; step *= 2; }
    size_t end = start + step < hi ? start + step + 1 : hi;
    while (start < end) {
        size_t m = start + (end - start) / 2;
        if (strict ? b->fp[m] <= x : b->fp[m] < x) start = m + 1; else end = m;
    }
    return start;
}
static size_t zb_upper(const zloc_build_t *b, uint64_t x, size_t lo, size_t hi) { return zb_gallop(b, x, lo, hi, 1); }
static size_t zb_lower(const zloc_build_t *b, uint64_t x, size_t lo, size_t hi) { return zb_gallop(b, x, lo, hi, 0); }

/*
 * A table over the projected keys [base, last] (inclusive) for `count` leaf starts, pre entry `pre`; its
 * fences are among [lo, hi), fence lo starting at or below base. Allocated, not filled (zb_step fills it).
 */
zloc_tab_t *zb_table(zloc_build_t *b, uint64_t base, uint64_t last, size_t count, node_t *pre, unsigned depth, size_t lo, size_t hi)
{
    uint64_t span = last - base + 1;
    uint64_t want = (uint64_t)1 << ceil_log2(count * SP_ZLOC_BPL < 8 ? 8 : (uint64_t)count * SP_ZLOC_BPL);
    unsigned lg_span = span ? ceil_log2(span) : 64, lg_want = ceil_log2(want);
    unsigned shift = lg_span > lg_want ? lg_span - lg_want : 0;
    while (((span - 1) >> shift) + 1 > ((uint64_t)1 << 28)) shift++;
    uint64_t nb = ((span - 1) >> shift) + 1;
    size_t bytes = tab_bytes(nb, depth);
    zloc_tab_t *tab = aligned_alloc(SP_CACHE_LINE, bytes);
    if (!tab) return NULL;
    if (zloc_push(&b->made, &b->nmade, &b->cap_made, tab)) { free(tab); return NULL; }
    HINT_TOUCH_RANGE(tab, sizeof *tab);
    tab->base  = base;
    tab->nb    = nb;
    tab->shift = shift;
    tab->depth = depth;
    tab->bad   = 0;
    tab->off   = depth ? 0 : b->lens->off;
    if (!depth) memcpy((zloc_lens_t *)zloc_lens(tab), b->lens, sizeof *b->lens);
    tab->pre   = hent_make(base, shift, idx_of(pre), 0, 0);
    b->st[b->sp++] = (zloc_frame_t){.tab = tab, .b = 0, .from = lo, .to = hi};
    if (!b->root) b->root = tab;
    return tab;
}

/* fill buckets for about *budget units; 1 when every table is filled, 0 if there is more, -1 out of memory */
int zb_step(zloc_build_t *b, long *budget)
{
    while (b->sp && *budget > 0) {
        zloc_frame_t *F = &b->st[b->sp - 1];
        zloc_tab_t *tab = F->tab;
        if (F->b == tab->nb) { b->sp--; continue; }
        uint64_t bk = F->b++;
        uint64_t s = tab->base + (bk << tab->shift);
        uint64_t end = tab->shift >= 63 || s + ((uint64_t)1 << tab->shift) < s ? UINT64_MAX : s + ((uint64_t)1 << tab->shift);
        size_t a = zb_upper(b, s, F->from, F->to), z = zb_lower(b, end, a, F->to);   /* fences strictly inside (s, end): a..z-1 */
        if (a == 0) a = 1;                                  /* (fence 0 starts at or below every bucket) */
        if (z < a) z = a;
        size_t inner = z - a;
        F->from = z - 1;                                      /* the next bucket starts at end: fence z-1 is at or below it */
        HINT_TOUCH(&tab->e[bk]);
        *budget -= 3;                                       /* a bucket: about 10 ns (two short searches, one entry) */
        if (inner >= SP_ZLOC_T && tab->depth < SP_ZLOC_MAXDEPTH && b->fp[z - 1] > b->fp[a]) {
            zloc_tab_t *sub = zb_table(b, b->fp[a], b->fp[z - 1], inner, b->f[a - 1].leaf, tab->depth + 1, a, z);
            uint64_t e;
            if (!sub) return -1;
            if (!hent_make_sub(sub, &e)) { fprintf(stderr, "signpost: zloc table address does not fit an entry\n"); abort(); }
            tab->e[bk] = e;
            *budget -= 4;
        } else {
            tab->e[bk] = hent_make(s, tab->shift, idx_of(b->f[a - 1].leaf), inner ? idx_of(b->f[a].leaf) : 0, inner ? b->fp[a] : 0);
        }
    }
    return b->sp == 0;
}
