/* zoom.c -- building the hierarchy of tables; the design is in zoom.h */
#include <stdlib.h>
#include "hint/hint.h"
#include "hint/models/zoom/zoom.h"

static unsigned ceil_log2(uint64_t x) { return x <= 1 ? 0 : 64 - (unsigned)__builtin_clzll(x - 1); }

void hint_zoom_free_tree(void *p)
{
    zoom_tab_t *tab = p;
    if (!tab) return;
    for (uint64_t b = 0; b < tab->nb; b++)
        if (hent_is_sub(tab->e[b])) hint_zoom_free_tree(hent_sub_ptr(tab->e[b]));
    free(tab);
}

typedef struct {
    const hint_fence_t *f;       /* the leaves, left to right */
    uint64_t           *fp;      /* their projected starts, strictly increasing, fp[0] = 0 */
    size_t              n;
    uint64_t            bytes, tables, max_depth;
    int                 failed;
} build_t;

/* first index with fp[i] > x, and first with fp[i] >= x */
static size_t upper(const build_t *c, uint64_t x)
{
    size_t lo = 0, hi = c->n;
    while (lo < hi) { size_t m = lo + (hi - lo) / 2; if (c->fp[m] <= x) lo = m + 1; else hi = m; }
    return lo;
}
static size_t lower(const build_t *c, uint64_t x)
{
    size_t lo = 0, hi = c->n;
    while (lo < hi) { size_t m = lo + (hi - lo) / 2; if (c->fp[m] < x) lo = m + 1; else hi = m; }
    return lo;
}

static inline uint32_t leaf_idx(const build_t *c, size_t rank) { return node_index(c->f[rank].leaf); }

/*
 * A table over the projected keys [base, last] (inclusive) that holds `count` leaf starts.
 * `pre_rank` is the rank of the leaf that covers the keys just below base (sub-tables).
 */
static zoom_tab_t *build_tab(build_t *c, uint64_t base, uint64_t last, size_t count, size_t pre_rank, unsigned depth)
{
    uint64_t span = last - base + 1;
    uint64_t want = (uint64_t)1 << ceil_log2(count * SP_ZOOM_BPL < 8 ? 8 : (uint64_t)count * SP_ZOOM_BPL);
    unsigned lg_span = ceil_log2(span), lg_want = ceil_log2(want);
    unsigned shift = lg_span > lg_want ? lg_span - lg_want : 0;
    while (((span - 1) >> shift) + 1 > ((uint64_t)1 << 28)) shift++;
    uint64_t nb = ((span - 1) >> shift) + 1;

    size_t bytes = (sizeof(zoom_tab_t) + nb * sizeof(uint64_t) + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1);
    zoom_tab_t *tab = aligned_alloc(SP_CACHE_LINE, bytes);
    if (!tab) { c->failed = 1; return NULL; }
    HINT_TOUCH_RANGE(tab, bytes);                           /* a new table is written in full */
    tab->base  = base;
    tab->nb    = nb;
    tab->shift = shift;
    tab->depth = depth;
    tab->pre   = hent_make(base, shift, leaf_idx(c, pre_rank), 0, 0);
    memset(tab->e, 0, nb * sizeof(uint64_t));
    c->bytes += bytes;
    c->tables++;
    if (depth > c->max_depth) c->max_depth = depth;

    for (uint64_t b = 0; b < nb && !c->failed; b++) {
        uint64_t s = base + (b << shift);
        uint64_t end = shift >= 63 ? UINT64_MAX : s + ((uint64_t)1 << shift);   /* exclusive */
        size_t a = upper(c, s), z = lower(c, end);          /* the leaf starts strictly inside (s, end) are a..z-1 */
        size_t inner = z > a ? z - a : 0;
        uint64_t e;
        if (inner >= SP_ZOOM_T && depth < SP_ZOOM_MAXDEPTH && c->fp[z - 1] > c->fp[a]) {
            zoom_tab_t *sub = build_tab(c, c->fp[a], c->fp[z - 1], inner, a - 1, depth + 1);
            if (!sub || !hent_make_sub(sub, &e)) {
                if (sub) { hint_zoom_free_tree(sub); fprintf(stderr, "signpost: zoom table address does not fit an entry\n"); abort(); }
                break;
            }
        } else {
            e = hent_make(s, shift, leaf_idx(c, a - 1), inner ? leaf_idx(c, a) : 0, inner ? c->fp[a] : 0);
        }
        tab->e[b] = e;
    }
    return tab;
}

int hint_zoom_build(hint_zoom_t *h, struct sp *t)
{
    size_t cap = 1 << 12;
    hint_fence_t *f = NULL;
    hint_snap_t snap;
    for (;;) {
        free(f);
        f = malloc(cap * sizeof *f);
        if (!f) return -1;
        sp_leaf_snapshot(t, f, cap, &snap);
        if (snap.n < cap) break;
        cap *= 4;
    }
    if (!snap.n || !snap.has_keys) { free(f); return -1; }

    build_t c = {.f = f, .n = snap.n};
    c.fp = malloc(snap.n * sizeof *c.fp);
    if (!c.fp) { free(f); return -1; }
    for (size_t i = 0; i < snap.n; i++) c.fp[i] = sp_key_proj(f[i].lo);

    uint64_t base = sp_key_proj(snap.kmin), kmax = sp_key_proj(snap.kmax);
    uint64_t last = kmax + (kmax - base) / 4 < kmax ? UINT64_MAX : kmax + (kmax - base) / 4;   /* room for keys that keep growing */
    zoom_tab_t *top = build_tab(&c, base, last, snap.n, 0, 0);
    free(c.fp);
    free(f);
    if (!top || c.failed) { hint_zoom_free_tree(top); return -1; }

    __atomic_store_n(&h->bytes, c.bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&h->tables, c.tables, __ATOMIC_RELAXED);
    __atomic_store_n(&h->max_depth, c.max_depth, __ATOMIC_RELAXED);
    __atomic_store_n(&h->leaves, snap.n, __ATOMIC_RELAXED);     /* a recount; events in flight make it approximate */
    __atomic_store_n(&h->built_leaves, snap.n, __ATOMIC_RELAXED);
    __atomic_store_n(&h->range_miss, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&h->deepened, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&h->rebuilds, 1, __ATOMIC_RELAXED);
    zoom_tab_t *old = __atomic_exchange_n(&h->cur, top, __ATOMIC_ACQ_REL);
    if (old) {
#if SP_FEAT_EBR
        ebr_retire(old, hint_zoom_free_tree);
#else
        hint_zoom_free_tree(old);
#endif
    }
    return 0;
}

/* ---- maintenance ---- */

static inline uint32_t idx_of(node_t *n) { return n ? node_index(n) : 0; }

/*
 * The leaf-pair entry that serves projected key kp, the way hint_zoom_land finds it: the
 * deepest table is entered through sub-table pointers. Returns 0 if there is none (outside
 * the top table, or below a sub-table's base: its `pre` entry is not maintained).
 */
static int locate(zoom_tab_t *tab, uint64_t kp, zoom_tab_t **ot, uint64_t *ob, uint64_t *os)
{
    if (kp < tab->base) return 0;
    uint64_t b = (kp - tab->base) >> tab->shift;
    if (b >= tab->nb) return 0;
    for (;;) {
        uint64_t e = SP_RD_ACQ(tab->e[b]);
        if (!hent_is_sub(e)) {
            *ot = tab; *ob = b; *os = tab->base + (b << tab->shift);
            return 1;
        }
        zoom_tab_t *sub = hent_sub_ptr(e);
        if (kp < sub->base) return 0;
        tab = sub;
        b = (kp - tab->base) >> tab->shift;
        if (b >= tab->nb) b = tab->nb - 1;
    }
}

/*
 * The buckets that start in [from, to) now belong to `owner`; `succ` is the leaf that starts at
 * `to`. Leaf-pair entries are rewritten, sub-tables are entered (the pointer stays), and each
 * visited entry costs one unit of the shared budget: the locks are held, so the work is bounded.
 * An entry we do not reach still names a leaf with lo <= its bucket start, which is all a hint needs.
 */
static void fill(zoom_tab_t *tab, uint32_t oi, uint64_t from, uint64_t to, uint32_t si, uint64_t nf, unsigned *budget)
{
    if (to <= tab->base) return;
    uint64_t b = from > tab->base ? (from - tab->base) >> tab->shift : 0;    /* the bucket that contains `from` */
    for (; b < tab->nb && *budget; b++) {
        uint64_t s = tab->base + (b << tab->shift);
        if (s >= to) break;
        (*budget)--;
        uint64_t e = SP_RD_ACQ(tab->e[b]);
        if (hent_is_sub(e)) {                               /* a sub-table that overlaps the range, even if its bucket starts before it */
            zoom_tab_t *sub = hent_sub_ptr(e);
            if (s >= from && sub->base >= from) SP_WR(sub->pre, hent_make(sub->base, sub->shift, oi, 0, 0));
            fill(sub, oi, from, to, si, nf, budget);
        } else if (s >= from) {                             /* the bucket that contains `from` but starts before it is fixed by the caller */
            HINT_TOUCH(&tab->e[b]);
            SP_WR(tab->e[b], hent_make(s, tab->shift, oi, si, nf));
        }
    }
}

static inline void swap_entry(zoom_tab_t *tab, uint64_t b, uint64_t old, uint64_t nw)
{
    if (nw != old) __atomic_compare_exchange_n(&tab->e[b], &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

void hint_zoom_on_split(hint_zoom_t *h, const hint_split_t *ev)
{
    node_t *left = ev->left, *right = ev->right;
    uint64_t leaves = __atomic_add_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    zoom_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (tab) {
        uint64_t rl = sp_key_proj(ev->right_lo), rh = sp_key_proj(ev->right_hi), s, b;
        zoom_tab_t *at;
        unsigned budget = SP_ZOOM_SET_CAP;
        fill(tab, idx_of(right), rl, rh, idx_of(ev->succ), ev->succ ? rh : 0, &budget);

        /* the bucket that contains right_lo but starts before it: its `next` is now `right` */
        if (locate(tab, rl, &at, &b, &s)) {
            if (s < rl) {
                HINT_TOUCH(&at->e[b]);
                uint64_t old = SP_RD(at->e[b]), ll = sp_key_proj(ev->left_lo);
                uint32_t li = idx_of(left);
                uint32_t leaf = ll <= s ? li : hent_e_leaf(old);
                if (ll > s && hent_e_next(old) == li)
                    ;                                       /* `left` starts inside this bucket and already serves keys >= its start */
                else
                    swap_entry(at, b, old, hent_make(s, at->shift, leaf, idx_of(right), rl));
            }
        } else if (rl < tab->base || ((rl - tab->base) >> tab->shift) >= tab->nb) {
            __atomic_add_fetch(&h->range_miss, 1, __ATOMIC_RELAXED);
        }
    }

    int want = tab ? (leaves > 2 * __atomic_load_n(&h->built_leaves, __ATOMIC_RELAXED) + 16 ||
                      __atomic_load_n(&h->range_miss, __ATOMIC_RELAXED) > leaves / 256 + 8)
                   : leaves >= SP_ZOOM_MIN_LEAVES;
    if (want) SP_WR(h->want, 1);
}

void hint_zoom_on_unlink(hint_zoom_t *h, const hint_unlink_t *ev)
{
    __atomic_sub_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    zoom_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!tab) return;
    uint64_t dl = sp_key_proj(ev->dead_lo), dh = sp_key_proj(ev->dead_hi), b, s;
    zoom_tab_t *at;
    node_t *succ = ev->succ;
    uint64_t nf = succ ? dh : 0;
    unsigned budget = SP_ZOOM_SET_CAP;
    fill(tab, idx_of(ev->left), dl, dh, idx_of(succ), nf, &budget);

    /* the bucket that starts before dead_lo and named `dead` as its `next` */
    if (locate(tab, dl, &at, &b, &s) && s < dl) {
        HINT_TOUCH(&at->e[b]);
        uint64_t old = SP_RD(at->e[b]);
        if (hent_e_next(old) == idx_of(ev->dead))
            swap_entry(at, b, old, hent_make(s, at->shift, hent_e_leaf(old), idx_of(succ), nf));
    }
}

/* ---- feedback (outside locks) ---- */

/* the entry that served `key`, recomputed from the leaf the operation really ended on */
static void repair(hint_zoom_t *h, struct sp *t, zoom_tab_t *top, sp_key_t key, node_t *leaf)
{
    uint64_t b, s;
    zoom_tab_t *tab;
    hint_node_t ln;
    if (!locate(top, sp_key_proj(key), &tab, &b, &s)) return;
    if (!sp_node_read(t, leaf, &ln) || ln.level != 0) return;   /* changed since the operation: the next one repairs */
    HINT_TOUCH(&tab->e[b]);
    uint64_t old = SP_RD(tab->e[b]), lo = sp_key_proj(ln.lo), nw;
    if (lo <= s) {
        nw = hent_make(s, tab->shift, idx_of(leaf), idx_of(ln.next), ln.next ? sp_key_proj(ln.hi) : 0);
    } else {                                                /* the leaf starts inside the bucket: it is the `next` */
        nw = hent_make(s, tab->shift, hent_e_leaf(old), idx_of(leaf), lo);
    }
    if (nw != old && __atomic_compare_exchange_n(&tab->e[b], &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        __atomic_fetch_add(&h->repairs, 1, __ATOMIC_RELAXED);
}

/*
 * A landing needed 2+ steps: the bucket that served the key holds several leaf starts the entry cannot
 * tell apart (a clump that grew after the build). Collect the leaves that start inside the bucket by
 * walking right from the entry's leaf (sp_node_read: anything odd just stops the walk), build a table fitted to them and CAS it over the entry. Tables are never freed here: the loser
 * of a race frees its own unpublished table, replaced hierarchies go through EBR at the next rebuild.
 */
static void deepen(hint_zoom_t *h, zoom_tab_t *tab, uint64_t b, uint64_t s, struct sp *t)
{
    if (tab->depth >= SP_ZOOM_MAXDEPTH) return;
    uint64_t old = SP_RD_ACQ(tab->e[b]);
    if (hent_is_sub(old)) return;
    uint64_t end = tab->shift >= 63 ? UINT64_MAX : s + ((uint64_t)1 << tab->shift);
    node_t *n = node_from_index(hent_e_leaf(old));
    if (!n) return;

    enum { CAP = SP_ZOOM_DEEPEN_CAP + 1 };
    hint_fence_t *f = malloc(CAP * sizeof *f);
    uint64_t *fp = malloc(CAP * sizeof *fp);
    if (!f || !fp) { free(f); free(fp); return; }
    size_t cnt = 0;
    hint_node_t ni;
    for (unsigned hops = 0;; hops++) {                                          /* the leaf that holds s */
        if (!sp_node_read(t, n, &ni) || ni.level != 0 || sp_key_proj(ni.lo) > s) goto out;
        if (hops == 64 || !ni.next || sp_key_proj(ni.hi) > s) break;
        n = ni.next;
    }
    f[0] = (hint_fence_t){.leaf = n, .lo = ni.lo};
    fp[0] = 0;
    cnt = 1;
    for (n = ni.next; n && cnt < CAP; n = ni.next) {
        if (!sp_node_read(t, n, &ni) || ni.level != 0) break;
        uint64_t lo = sp_key_proj(ni.lo);
        if (lo >= end || lo <= (cnt > 1 ? fp[cnt - 1] : s)) break;
        f[cnt] = (hint_fence_t){.leaf = n, .lo = ni.lo};
        fp[cnt++] = lo;
    }
    if (cnt - 1 < SP_ZOOM_T || fp[cnt - 1] <= fp[1]) goto out;

    build_t c = {.f = f, .fp = fp, .n = cnt};
    zoom_tab_t *sub = build_tab(&c, fp[1], fp[cnt - 1], cnt - 1, 0, tab->depth + 1);
    uint64_t e;
    if (!sub || c.failed || !hent_make_sub(sub, &e)) { hint_zoom_free_tree(sub); goto out; }
    if (__atomic_compare_exchange_n(&tab->e[b], &old, e, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        __atomic_fetch_add(&h->bytes, c.bytes, __ATOMIC_RELAXED);
        __atomic_fetch_add(&h->tables, c.tables, __ATOMIC_RELAXED);
        if (c.max_depth > SP_RD(h->max_depth)) SP_WR(h->max_depth, c.max_depth);   /* statistic: a lost update is harmless */
        uint64_t d = __atomic_add_fetch(&h->deepened, 1, __ATOMIC_RELAXED);
        if (d > __atomic_load_n(&h->built_leaves, __ATOMIC_RELAXED) / 4 + 16) SP_WR(h->want, 1);   /* fold them into a fresh build */
    } else {
        hint_zoom_free_tree(sub);
    }
out:
    free(f);
    free(fp);
}

void hint_zoom_feedback_slow(hint_zoom_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (SP_RD(h->frozen)) return;
    if (SP_RD(h->want)) {
        uint32_t zero = 0;
        if (__atomic_compare_exchange_n(&h->building, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            SP_WR(h->want, 0);
            hint_zoom_build(h, t);
            __atomic_store_n(&h->building, 0, __ATOMIC_RELEASE);
            return;
        }
    }
    if (o->outcome == SP_OBS_HIT && !o->level) return;      /* a hit through an internal node: the entry names a recycled leaf */
    zoom_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!top) return;
    uint64_t kp = sp_key_proj(key), b, s;
    zoom_tab_t *tab;
    int bad = o->outcome == SP_OBS_FALLBACK || (o->outcome == SP_OBS_WALKED && o->hops >= 2);
    if (!locate(top, kp, &tab, &b, &s)) return;
    if (bad && ((kp - tab->base) >> tab->shift) >= tab->nb) {
        /* above the fitted range of a sub-table: it serves the keys of leaves that appeared after the build.
           Nothing to repair or deepen here; enough of them is a reason to rebuild. */
        uint64_t miss = __atomic_add_fetch(&h->range_miss, 1, __ATOMIC_RELAXED);
        if (miss > SP_RD(h->leaves) / 256 + 8) SP_WR(h->want, 1);
        return;
    }
    if (o->leaf) repair(h, t, top, key, o->leaf);
    if (bad) deepen(h, tab, b, s, t);
}
