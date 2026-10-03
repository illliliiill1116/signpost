/* zloc.c -- the hierarchy of tables, fitted to the leaves and kept up to date locally or by relay; the design is in zloc.h */
#include <stdlib.h>
#include "hint/hint.h"
#include "hint/models/zloc/zloc.h"

static unsigned ceil_log2(uint64_t x) { return x <= 1 ? 0 : 64 - (unsigned)__builtin_clzll(x - 1); }
static size_t tab_bytes(uint64_t nb, unsigned depth)       /* a top table (depth 0) has its lens after the entries */
{
    size_t n = sizeof(zloc_tab_t) + nb * sizeof(uint64_t) + (depth ? 0 : sizeof(zloc_lens_t));
    return (n + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1);
}
static inline uint32_t idx_of(node_t *n) { return n ? node_index(n) : 0; }

void hint_zloc_free_tree(void *p)
{
    zloc_tab_t *tab = p;
    if (!tab) return;
    for (uint64_t b = 0; b < tab->nb; b++)
        if (hent_is_sub(tab->e[b])) hint_zloc_free_tree(hent_sub_ptr(tab->e[b]));
    free(tab);
}

static void free_alone(void *p) { free(p); }               /* a table whose sub-tables live on elsewhere */

static void retire_alone(void *p)
{
#if SP_FEAT_EBR
    ebr_retire(p, free_alone);
#else
    free(p);
#endif
}

static void retire_tree(zloc_tab_t *tab)
{
#if SP_FEAT_EBR
    ebr_retire(tab, hint_zloc_free_tree);
#else
    hint_zloc_free_tree(tab);
#endif
}

/* bytes of a table and everything below it */
static uint64_t tree_bytes(const zloc_tab_t *tab)
{
    uint64_t n = tab_bytes(tab->nb, tab->depth);
    for (uint64_t b = 0; b < tab->nb; b++) {
        uint64_t e = SP_RD_ACQ(tab->e[b]);                  /* repairs CAS entries meanwhile */
        if (hent_is_sub(e)) n += tree_bytes(hent_sub_ptr(e));
    }
    return n;
}

static int push(void ***v, size_t *n, size_t *cap, void *p)
{
    if (*n == *cap) {
        size_t c = *cap ? 2 * *cap : 16;
        void **nv = realloc(*v, c * sizeof *nv);
        if (!nv) return -1;
        *v = nv;
        *cap = c;
    }
    (*v)[(*n)++] = p;
    return 0;
}

/* ---- tables fitted to fences, built a bucket at a time ---- */

static void zb_drop(zloc_build_t *b, int keep_tables)
{
    if (!keep_tables) for (size_t i = 0; i < b->nmade; i++) free(b->made[i]);   /* alone: unfilled entries are garbage */
    free(b->made);
    free(b->f);
    free(b->fp);
    memset(b, 0, sizeof *b);
}

static int zb_fence(zloc_build_t *b, node_t *leaf, sp_key_t lo, uint64_t lp)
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
    (void)lo;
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
static zloc_tab_t *zb_table(zloc_build_t *b, uint64_t base, uint64_t last, size_t count, node_t *pre, unsigned depth, size_t lo, size_t hi)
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
    if (push(&b->made, &b->nmade, &b->cap_made, tab)) { free(tab); return NULL; }
    HINT_TOUCH_RANGE(tab, sizeof *tab);
    tab->base  = base;
    tab->nb    = nb;
    tab->shift = shift;
    tab->depth = depth;
    tab->bad   = 0;
    tab->off   = depth ? 0 : b->lens->off;
    if (!depth) memcpy((zloc_lens_t *)zloc_lens(tab), b->lens, sizeof *b->lens);
    tab->pre   = hent_make(base, shift, idx_of(pre), 0, 0);
    b->bytes += bytes;
    b->tables++;
    if (depth > b->max_depth) b->max_depth = depth;
    b->st[b->sp++] = (zloc_frame_t){.tab = tab, .b = 0, .from = lo, .to = hi};
    if (!b->root) b->root = tab;
    return tab;
}

/* fill buckets for about *budget units; 1 when every table is filled, 0 if there is more, -1 out of memory */
static int zb_step(zloc_build_t *b, long *budget)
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

/* ---- maintenance ---- */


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

static int locate_at(zloc_tab_t *tab, uint64_t kp, where_t *w)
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

static int locate(zloc_tab_t *tab, uint64_t kp, zloc_tab_t **ot, uint64_t *ob, uint64_t *os)
{
    where_t w;
    if (!locate_at(tab, kp, &w)) return 0;
    *ot = w.tab; *ob = w.b; *os = w.s;
    return 1;
}

/* the smallest key whose projection under L is p (the prefix, then p's 8 bytes; cut at the longest key), in buf */
static sp_key_t lens_key(const zloc_lens_t *L, uint64_t p, uint8_t buf[SP_KEY_MAX_LEN])
{
    if (!L->off) return sp_key_from_proj(p, 0);
    size_t len = L->off + 8 < SP_KEY_MAX_LEN ? L->off + 8 : SP_KEY_MAX_LEN;
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(i < L->off ? L->pw[i / 8] >> (56 - 8 * (i % 8)) : p >> (56 - 8 * (i - L->off)));
    return sp_key_from_bytes(buf, len);
}

static int lens_eq(const zloc_lens_t *a, const zloc_lens_t *b)
{
    return a->off == b->off && !memcmp(a->pw, b->pw, sizeof a->pw);
}

/*
 * The lens of a whole-tree fit: the common prefix of the smallest and the largest key, less
 * SP_ZLOC_LENS_ROOM bytes. They are read in one go (a key read from a record is only good during this
 * operation). Anything odd (empty leaves at either end, a node being written) gives offset 0.
 */
static void lens_probe(struct sp *t, zloc_lens_t *L)
{
    memset(L, 0, sizeof *L);
    hint_node_t a, z;
    node_t *n = sp_node_cover(t, SP_KEY_MIN, 0);
    for (unsigned hops = 0;; hops++, n = a.next) {          /* the first leaf that holds keys */
        if (hops == 64 || !n || !sp_node_read(t, n, &a) || a.level) return;
        if (a.num) break;
    }
    uint8_t x[SP_KEY_MAX_LEN], y[SP_KEY_MAX_LEN];
    memset(y, 0xFF, sizeof y);
    n = sp_node_cover(t, sp_key_from_bytes(y, SP_KEY_MAX_LEN), 0);   /* the last leaf: it covers the largest possible key */
    if (!n || !sp_node_read(t, n, &z) || z.level || !z.num) return;
    size_t lx = sp_key_bytes(a.first, 0, x, sizeof x), ly = sp_key_bytes(z.last, 0, y, sizeof y), c = 0;
    while (c < lx && c < ly && x[c] == y[c]) c++;
    if (c <= SP_ZLOC_LENS_ROOM) return;
    L->off = (uint32_t)(c - SP_ZLOC_LENS_ROOM);
    for (size_t i = 0; i < L->off; i++) L->pw[i / 8] |= (uint64_t)x[i] << (56 - 8 * (i % 8));
}

/*
 * The buckets that start in [from, to) now belong to `owner`; `succ` is the leaf that starts at
 * `to`. Leaf-pair entries are rewritten, sub-tables are entered (the pointer stays), and each
 * visited entry costs one unit of the shared budget: the locks are held, so the work is bounded.
 * An entry we do not reach still names a leaf with lo <= its bucket start, which is all a hint needs.
 */
static void fill(zloc_tab_t *tab, uint32_t oi, uint64_t from, uint64_t to, uint32_t si, uint64_t nf, unsigned *budget)
{
    if (to <= tab->base) return;
    uint64_t b = from > tab->base ? (from - tab->base) >> tab->shift : 0;    /* the bucket that contains `from` */
    for (; b < tab->nb && *budget; b++) {
        uint64_t s = tab->base + (b << tab->shift);
        if (s >= to) break;
        (*budget)--;
        uint64_t e = SP_RD_ACQ(tab->e[b]);
        if (hent_is_sub(e)) {                               /* a sub-table that overlaps the range, even if its bucket starts before it */
            zloc_tab_t *sub = hent_sub_ptr(e);
            if (s >= from && sub->base >= from) SP_WR(sub->pre, hent_make(sub->base, sub->shift, oi, 0, 0));
            fill(sub, oi, from, to, si, nf, budget);
        } else if (s >= from) {                             /* the bucket that contains `from` but starts before it is fixed by the caller */
            HINT_TOUCH(&tab->e[b]);
            SP_WR(tab->e[b], hent_make(s, tab->shift, oi, si, nf));
        }
    }
}

static inline void swap_entry(zloc_tab_t *tab, uint64_t b, uint64_t old, uint64_t nw)
{
    if (nw != old) __atomic_compare_exchange_n(&tab->e[b], &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

void hint_zloc_on_split(hint_zloc_t *h, const hint_split_t *ev)
{
    node_t *left = ev->left, *right = ev->right;
    uint64_t leaves = __atomic_add_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    zloc_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (tab) {
        uint64_t rl = zloc_proj(tab, ev->right_lo), rh = zloc_proj(tab, ev->right_hi), s, b;
        zloc_tab_t *at;
        unsigned budget = SP_ZLOC_SET_CAP;
        fill(tab, idx_of(right), rl, rh, idx_of(ev->succ), ev->succ ? rh : 0, &budget);

        /* the bucket that contains right_lo but starts before it: its `next` is now `right` */
        if (locate(tab, rl, &at, &b, &s)) {
            if (s < rl) {
                HINT_TOUCH(&at->e[b]);
                uint64_t old = SP_RD(at->e[b]), ll = zloc_proj(tab, ev->left_lo);
                uint32_t li = idx_of(left);
                uint32_t leaf = ll <= s ? li : hent_e_leaf(old);
                if (ll > s && hent_e_next(old) == li)
                    ;                                       /* `left` starts inside this bucket and already serves keys >= its start */
                else
                    swap_entry(at, b, old, hent_make(s, at->shift, leaf, idx_of(right), rl));
            }
        }
    }

    /* the seed when there is nothing yet; once the tree has doubled since the top table was fitted, a fit relay */
    if (!tab) {
        if (leaves >= SP_ZLOC_MIN_LEAVES && !SP_RD(h->want)) { SP_WR(h->want, 1); SP_WR(h->duty, 1); }
    } else if (leaves > 2 * __atomic_load_n(&h->built_leaves, __ATOMIC_RELAXED) + 16 && !SP_RD(h->grow)) {
        SP_WR(h->grow, 1);
        SP_WR(h->duty, 1);
    }
}

void hint_zloc_on_unlink(hint_zloc_t *h, const hint_unlink_t *ev)
{
    __atomic_sub_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    zloc_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!tab) return;
    uint64_t dl = zloc_proj(tab, ev->dead_lo), dh = zloc_proj(tab, ev->dead_hi), b, s;
    zloc_tab_t *at;
    node_t *succ = ev->succ;
    uint64_t nf = succ ? dh : 0;
    unsigned budget = SP_ZLOC_SET_CAP;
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
static void repair(hint_zloc_t *h, struct sp *t, zloc_tab_t *top, sp_key_t key, node_t *leaf)
{
    uint64_t b, s;
    zloc_tab_t *tab;
    hint_node_t ln;
    if (!locate(top, zloc_proj(top, key), &tab, &b, &s)) return;
    if (!sp_node_read(t, leaf, &ln) || ln.level != 0) return;   /* changed since the operation: the next one repairs */
    HINT_TOUCH(&tab->e[b]);
    uint64_t old = SP_RD(tab->e[b]), lo = zloc_proj(top, ln.lo), nw;
    if (lo <= s) {
        nw = hent_make(s, tab->shift, idx_of(leaf), idx_of(ln.next), ln.next ? zloc_proj(top, ln.hi) : 0);
    } else {                                                /* the leaf starts inside the bucket: it is the `next` */
        nw = hent_make(s, tab->shift, hent_e_leaf(old), idx_of(leaf), lo);
    }
    if (nw != old && __atomic_compare_exchange_n(&tab->e[b], &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        __atomic_fetch_add(&h->repairs, 1, __ATOMIC_RELAXED);
}


/* ---- fitting one bucket at once (small) ---- */

static uint64_t bucket_end(uint64_t s, unsigned shift)
{
    return shift >= 63 || s + ((uint64_t)1 << shift) < s ? UINT64_MAX : s + ((uint64_t)1 << shift);
}

/*
 * (Re)fit the bucket [s, s + 2^tab->shift) of `tab`, whose entry is `old` (a leaf pair: deepen; a sub-table:
 * refit): list the leaves that start inside the bucket by walking right from `from`, a leaf with lo <= s
 * (sp_node_read: anything odd just stops the walk), build a table fitted to them with a quarter of headroom
 * above the last one, and CAS it over the entry; a replaced sub-table goes through EBR. Returns 1, having
 * changed nothing, when more than SP_ZLOC_DEEPEN_CAP leaves start in the bucket: that is a fit relay's job.
 */
static int fit_bucket(hint_zloc_t *h, const zloc_tab_t *top, zloc_tab_t *tab, uint64_t bk, uint64_t s, uint64_t old, node_t *from, struct sp *t)
{
    if (tab->depth >= SP_ZLOC_MAXDEPTH || !from) return 0;
    uint64_t end = bucket_end(s, tab->shift);
    zloc_build_t b = {0};
    node_t *n = from;
    hint_node_t ni;
    for (unsigned hops = 0;; hops++) {                                          /* the leaf that holds s */
        if (!sp_node_read(t, n, &ni) || ni.level != 0 || zloc_proj(top, ni.lo) > s) return 0;
        if (hops == 64 || !ni.next || zloc_proj(top, ni.hi) > s) break;
        n = ni.next;
    }
    if (zb_fence(&b, n, ni.lo, 0)) goto out;
    for (n = ni.next; n; n = ni.next) {
        if (b.n == SP_ZLOC_DEEPEN_CAP + 1) { zb_drop(&b, 0); return 1; }
        if (!sp_node_read(t, n, &ni) || ni.level != 0) break;
        uint64_t lo = zloc_proj(top, ni.lo);
        if (lo >= end || lo <= (b.n > 1 ? b.fp[b.n - 1] : s)) break;
        if (zb_fence(&b, n, ni.lo, lo)) goto out;
    }
    if (b.n - 1 < SP_ZLOC_T || b.fp[b.n - 1] <= b.fp[1]) goto out;

    uint64_t last = b.fp[b.n - 1], room = (last - b.fp[1]) / 4;                 /* headroom for growth at the end */
    last = end - 1 - last < room ? end - 1 : last + room;
    zloc_tab_t *sub = zb_table(&b, b.fp[1], last, b.n - 1, b.f[0].leaf, tab->depth + 1, 1, b.n);
    long budget = __LONG_MAX__;
    uint64_t e;
    if (!sub || zb_step(&b, &budget) != 1 || !hent_make_sub(sub, &e)) goto out;
    if (__atomic_compare_exchange_n(&tab->e[bk], &old, e, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        __atomic_fetch_add(&h->bytes, b.bytes, __ATOMIC_RELAXED);
        __atomic_fetch_add(&h->tables, b.tables, __ATOMIC_RELAXED);
        if (b.max_depth > SP_RD(h->max_depth)) SP_WR(h->max_depth, b.max_depth);   /* statistic: a lost update is harmless */
        if (hent_is_sub(old)) {
            zloc_tab_t *gone = hent_sub_ptr(old);
            __atomic_fetch_sub(&h->bytes, tree_bytes(gone), __ATOMIC_RELAXED);
            retire_tree(gone);
            __atomic_fetch_add(&h->refits, 1, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&h->deepened, 1, __ATOMIC_RELAXED);
        }
        zb_drop(&b, 1);
        return 0;
    }
out:
    zb_drop(&b, 0);
    return 0;
}

/* ---- relays ---- */

void hint_zloc_relay_abandon(hint_zloc_t *h)
{
    zloc_relay_t *r = &h->relay;
    if (r->kind == ZLOC_COPY) free(r->dst);                 /* alone: the sub-tables it holds still belong to src */
    zb_drop(&r->b, 0);
    free(r->trees);
    memset(r, 0, sizeof *r);
}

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

static int copy_dst(zloc_relay_t *r)
{
    zloc_tab_t *src = r->src;
    size_t bytes = tab_bytes(r->nb, 0);
    zloc_tab_t *d = aligned_alloc(SP_CACHE_LINE, bytes);
    if (!d) return 0;
    HINT_TOUCH_RANGE(d, sizeof *d);
    memcpy(d, src, sizeof *d);
    d->base = src->base + (r->off << src->shift);
    d->nb = r->nb;
    memcpy((zloc_lens_t *)zloc_lens(d), zloc_lens(src), sizeof(zloc_lens_t));
    d->bad = 0;
    r->dst = d;
    r->bytes = bytes;
    return 1;
}

/* the top table gets twice the buckets (seek: after dropping the empty ones at its low end) */
static void copy_start(hint_zloc_t *h, zloc_tab_t *top, int seek)
{
    zloc_relay_t *r = &h->relay;
    if (2 * top->nb > ((uint64_t)1 << 28)) return;
    memset(r, 0, sizeof *r);
    r->kind = ZLOC_COPY;
    r->src = top;
    r->seek = seek;
    r->nb = 2 * top->nb;
    if (!seek && !copy_dst(r)) { memset(r, 0, sizeof *r); return; }
    SP_WR(h->duty, 1);
}

static void copy_step(hint_zloc_t *h, struct sp *t, long budget)
{
    zloc_relay_t *r = &h->relay;
    zloc_tab_t *src = r->src;
    if (r->seek) {                                          /* a leaf read (a cache miss or two) costs 64 units, an entry copied 1 */
        uint64_t stop = src->nb - 1;                        /* keep at least the last bucket (the keys arrive above it) */
        for (; r->off < stop && budget > 0; r->off++, budget -= 64)
            if (holds_keys(t, src, SP_RD_ACQ(src->e[r->off]), src->base + (r->off << src->shift), bucket_end(src->base + (r->off << src->shift), src->shift))) break;
        if (budget <= 0 && r->off < stop) return;
        if (r->off) r->off--;                               /* the keys of that leaf may start in the bucket below */
        r->seek = 0;
        r->nb = r->off ? (src->nb - r->off) + (src->nb - r->off) / 4 + 1   /* what is left, a quarter to grow into (as a fit) */
                       : 2 * src->nb;
        if (!copy_dst(r)) { hint_zloc_relay_abandon(h); return; }
    }
    for (; r->drop < r->off && budget > 0; r->drop++, budget--) {                /* dropped buckets: their sub-tables go */
        uint64_t e = SP_RD_ACQ(src->e[r->drop]);
        if (hent_is_sub(e) && push(&r->trees, &r->ntrees, &r->cap_trees, hent_sub_ptr(e))) { hint_zloc_relay_abandon(h); return; }
    }
    zloc_tab_t *dst = r->dst;
    uint64_t upto = dst->nb - r->filled < (uint64_t)(budget > 0 ? budget : 0) ? dst->nb : r->filled + (uint64_t)(budget > 0 ? budget : 0);
    HINT_TOUCH_RANGE(&dst->e[r->filled], (upto - r->filled) * sizeof(uint64_t));
    for (; r->filled < upto; r->filled++) {                 /* the same bucket: entries and sub-tables move as they are */
        uint64_t i = r->off + r->filled;
        dst->e[r->filled] = i < src->nb ? SP_RD_ACQ(src->e[i]) : 0;
    }
    if (r->filled < dst->nb || r->drop < r->off) return;

    zloc_tab_t *exp = src;
    if (!__atomic_compare_exchange_n(&h->cur, &exp, dst, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { hint_zloc_relay_abandon(h); return; }
    /* readers that still hold src go on through it; the sub-tables it shares with dst outlive it */
    uint64_t gone = tab_bytes(src->nb, 0);
    retire_alone(src);
    for (size_t i = 0; i < r->ntrees; i++) { gone += tree_bytes(r->trees[i]); retire_tree(r->trees[i]); }
    __atomic_fetch_add(&h->bytes, r->bytes - gone, __ATOMIC_RELAXED);
    __atomic_fetch_add(&h->relays, 1, __ATOMIC_RELAXED);
    r->dst = NULL;                                          /* published */
    hint_zloc_relay_abandon(h);
}

/*
 * Fit the whole tree (whole: replaces the top table), or the bucket [rs, re) of a table at depth pd and
 * width 2^psh whose entry is `was` if a sub-table (else 0). Holding h->building, no relay running.
 */
static void fit_start(hint_zloc_t *h, int whole, uint64_t rs, uint64_t re, unsigned pd, unsigned psh, uint64_t was)
{
    zloc_relay_t *r = &h->relay;
    memset(r, 0, sizeof *r);
    r->kind = ZLOC_FIT;
    r->whole = whole;
    r->src = whole ? __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE) : NULL;
    r->rs = whole ? 0 : rs;
    r->re = whole ? UINT64_MAX : re;
    r->pd = pd;
    r->psh = psh;
    r->was = was;
    r->phase = whole ? ZLOC_PROBE : ZLOC_WALK;
    r->resume = whole ? 0 : rs;
    if (!whole) memcpy(&r->lens, zloc_lens(__atomic_load_n(&h->cur, __ATOMIC_ACQUIRE)), sizeof r->lens);
    r->b.lens = &r->lens;
    if (whole) {                                            /* room for every leaf at once: growing a big array copies it */
        size_t cap = SP_RD(h->leaves) + SP_RD(h->leaves) / 4 + 256;
        r->b.f = malloc(cap * sizeof *r->b.f);
        r->b.fp = malloc(cap * sizeof *r->b.fp);
        r->b.cap = r->b.f && r->b.fp ? cap : 0;
    }
    SP_WR(h->duty, 1);
}

static int fit_target(const hint_zloc_t *h, uint64_t s, unsigned depth)
{
    const zloc_relay_t *r = &h->relay;
    return r->kind == ZLOC_FIT && !r->whole && r->rs == s && r->pd == depth;
}

/*
 * The walk: the leaves of [rs, re) through the level-1 nodes above them, from r->resume on. A step goes on
 * from the node where the last one stopped (level-1 nodes are never unlinked, but it is checked: it must
 * still start at r->resume), else from a fresh descent. 1: done; 0: more (or a node was being written: the
 * next step tries again); -1: out of memory or no level 1. Costs: a fence 4 units, a descent 64.
 */
static int fit_walk(hint_zloc_t *h, struct sp *t, long *budget)
{
    zloc_relay_t *r = &h->relay;
    zloc_build_t *b = &r->b;
    hint_fence_t kids[SP_CAP];
    hint_node_t self;
    node_t *P = r->walk;
    size_t m = P ? sp_node_kids(t, P, kids, SP_CAP, &self) : 0;
    uint8_t kb[SP_KEY_MAX_LEN];
    if (!m || self.level != 1 || zloc_proj_l(&r->lens, self.lo) != r->resume) {
        if (!(P = sp_node_cover(t, lens_key(&r->lens, r->resume, kb), 1))) return -1;
        *budget -= 64;
        m = 0;
    }
    while (*budget > 0) {
        if (!m && (!(m = sp_node_kids(t, P, kids, SP_CAP, &self)) || self.level != 1)) { r->walk = NULL; return 0; }
        *budget -= 16 + 4 * (long)m;
        for (size_t i = 0; i < m; i++) {
            uint64_t lp = zloc_proj_l(&r->lens, kids[i].lo);
            if (lp >= r->re) return 1;
            if (!b->n || lp <= r->rs) {                     /* the leaf that holds rs: the last one starting at or below it */
                if (!b->n && zb_fence(b, kids[i].leaf, kids[i].lo, 0)) return -1;
                b->f[0] = (hint_fence_t){.lo = SP_KEY_MIN, .leaf = kids[i].leaf};
                continue;
            }
            if (lp <= (b->n == 1 ? r->rs : b->fp[b->n - 1])) continue;          /* out of order: read across a change */
            if (zb_fence(b, kids[i].leaf, kids[i].lo, lp)) return -1;
        }
        uint64_t hp = zloc_proj_l(&r->lens, self.hi);
        if (!self.next || hp >= r->re) return 1;
        r->resume = hp;
        r->walk = P = self.next;
        m = 0;
    }
    return 0;
}

/* the tables' geometry, once the leaves are known: -1 if there is nothing to fit */
static int fit_setup(hint_zloc_t *h)
{
    zloc_relay_t *r = &h->relay;
    zloc_build_t *b = &r->b;
    if (r->whole) {
        uint64_t base = r->kmin, kmax = r->kmax;
        if (kmax < base) kmax = base;
        uint64_t last = kmax + (kmax - base) / 4 < kmax ? UINT64_MAX : kmax + (kmax - base) / 4;   /* room for keys that keep growing */
        return zb_table(b, base, last, b->n, b->f[0].leaf, 0, 0, b->n) ? 0 : -1;
    }
    if (b->n < 1 + SP_ZLOC_T || b->fp[b->n - 1] <= b->fp[1]) return -1;
    uint64_t last = b->fp[b->n - 1], room = (last - b->fp[1]) / 4;
    last = r->re - 1 - last < room ? r->re - 1 : last + room;
    return zb_table(b, b->fp[1], last, b->n - 1, b->f[0].leaf, r->pd + 1, 1, b->n) ? 0 : -1;
}

/* the entry of bucket s of the table at depth `depth` and width 2^shift, found from the top table again */
static uint64_t *find_slot(zloc_tab_t *tab, uint64_t s, unsigned depth, unsigned shift)
{
    while (tab) {
        if (s < tab->base) return NULL;
        uint64_t b = (s - tab->base) >> tab->shift;
        if (b >= tab->nb) return NULL;
        if (tab->depth == depth) return tab->shift == shift && tab->base + (b << tab->shift) == s ? &tab->e[b] : NULL;
        uint64_t e = SP_RD_ACQ(tab->e[b]);
        if (!hent_is_sub(e)) return NULL;
        tab = hent_sub_ptr(e);
    }
    return NULL;
}

static void fit_publish(hint_zloc_t *h)
{
    zloc_relay_t *r = &h->relay;
    zloc_build_t *b = &r->b;
    int ok = 0;
    if (r->whole) {
        zloc_tab_t *exp = r->src;
        if (__atomic_compare_exchange_n(&h->cur, &exp, b->root, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            ok = 1;
            if (exp) retire_tree(exp);
            __atomic_store_n(&h->bytes, b->bytes, __ATOMIC_RELAXED);
            __atomic_store_n(&h->tables, b->tables, __ATOMIC_RELAXED);
            __atomic_store_n(&h->max_depth, b->max_depth, __ATOMIC_RELAXED);
            __atomic_store_n(&h->leaves, b->n, __ATOMIC_RELAXED);         /* a recount; events in flight make it approximate */
            __atomic_store_n(&h->built_leaves, b->n, __ATOMIC_RELAXED);
        }
    } else {
        zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
        uint64_t *slot = top && lens_eq(zloc_lens(top), &r->lens) ? find_slot(top, r->rs, r->pd, r->psh) : NULL, e;
        if (slot && hent_make_sub(b->root, &e)) {
            uint64_t old = SP_RD_ACQ(*slot);
            if ((r->was ? hent_is_sub(old) && old == r->was : !hent_is_sub(old)) &&
                __atomic_compare_exchange_n(slot, &old, e, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                ok = 1;
                if (hent_is_sub(old)) {
                    zloc_tab_t *gone = hent_sub_ptr(old);
                    __atomic_fetch_sub(&h->bytes, tree_bytes(gone), __ATOMIC_RELAXED);
                    retire_tree(gone);
                    __atomic_fetch_add(&h->refits, 1, __ATOMIC_RELAXED);
                } else {
                    __atomic_fetch_add(&h->deepened, 1, __ATOMIC_RELAXED);
                }
                __atomic_fetch_add(&h->bytes, b->bytes, __ATOMIC_RELAXED);
                __atomic_fetch_add(&h->tables, b->tables, __ATOMIC_RELAXED);
                if (b->max_depth > SP_RD(h->max_depth)) SP_WR(h->max_depth, b->max_depth);
            }
        }
    }
    if (!ok) { hint_zloc_relay_abandon(h); return; }
    __atomic_fetch_add(&h->relays, 1, __ATOMIC_RELAXED);
    zb_drop(b, 1);                                          /* the tables are the hierarchy's now */
    hint_zloc_relay_abandon(h);
}

/* a share of a fit relay, about `budget` units; returns 1 if it made progress */
static int fit_step(hint_zloc_t *h, struct sp *t, long budget)
{
    zloc_relay_t *r = &h->relay;
    zloc_build_t *b = &r->b;
    long start = budget;
    while (budget > 0 && r->kind == ZLOC_FIT) {
        hint_node_t nn;
        switch (r->phase) {
        case ZLOC_PROBE:                                    /* the lens: two descents and two leaf reads */
            lens_probe(t, &r->lens);
            budget -= 256;
            r->phase = ZLOC_WALK;
            break;
        case ZLOC_WALK: {
            size_t had = b->n;
            int rc = fit_walk(h, t, &budget);
            if (rc < 0) { hint_zloc_relay_abandon(h); return 1; }
            if (!rc) return b->n != had;
            if (!b->n) { hint_zloc_relay_abandon(h); return 1; }
            r->phase = r->whole ? ZLOC_KMIN : ZLOC_BUILD;
            r->at = 0;
            if (!r->whole && fit_setup(h)) { hint_zloc_relay_abandon(h); return 1; }
            break;
        }
        case ZLOC_KMIN:                                     /* the first leaf that holds keys (below a window: many do not) */
            for (; r->at < b->n && budget > 0; r->at++, budget -= 64)
                if (sp_node_read(t, b->f[r->at].leaf, &nn) && nn.level == 0 && nn.num) break;
            if (r->at == b->n) { hint_zloc_relay_abandon(h); return 1; }  /* no keys at all */
            if (budget <= 0) break;
            r->kmin = zloc_proj_l(&r->lens, nn.first);
            r->phase = ZLOC_KMAX;
            r->at = b->n;
            break;
        case ZLOC_KMAX:
            for (; r->at > 0 && budget > 0; budget -= 64) {
                r->at--;
                if (sp_node_read(t, b->f[r->at].leaf, &nn) && nn.level == 0 && nn.num) { r->kmax = zloc_proj_l(&r->lens, nn.last); r->at = SIZE_MAX; break; }
            }
            if (r->at != SIZE_MAX) {
                if (r->at == 0) r->kmax = r->kmin;          /* only the first leaf held keys */
                else break;
            }
            r->phase = ZLOC_BUILD;
            if (fit_setup(h)) { hint_zloc_relay_abandon(h); return 1; }
            break;
        case ZLOC_BUILD: {
            int rc = zb_step(b, &budget);
            if (rc < 0) { hint_zloc_relay_abandon(h); return 1; }
            if (rc) fit_publish(h);
            break;
        }
        }
    }
    return budget < start;
}

int hint_zloc_build(hint_zloc_t *h, struct sp *t)
{
    zloc_tab_t *before = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    hint_zloc_relay_abandon(h);
    fit_start(h, 1, 0, 0, 0, 0, 0);
    for (int idle = 0; h->relay.kind == ZLOC_FIT && idle < 1000; )
        idle = fit_step(h, t, __LONG_MAX__ / 2) ? 0 : idle + 1;    /* a node being written: try again */
    if (h->relay.kind) hint_zloc_relay_abandon(h);
    if (__atomic_load_n(&h->cur, __ATOMIC_ACQUIRE) == before) return -1;
    __atomic_fetch_add(&h->rebuilds, 1, __ATOMIC_RELAXED);
    SP_WR(h->want, 0);
    return 0;
}

/* ---- feedback (outside locks) ---- */

static inline uint64_t zloc_rnd(hint_zloc_t *h)
{
    uint64_t s = SP_RD(h->rng);
    s = s ? s : 0x2545F4914F6CDD1Dull;
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    SP_WR(h->rng, s);
    return s;
}

/*
 * One sampled bad landing for `tab` (one in four is counted): is it time to repair it? `at` is its share:
 * a refit walks about as many leaves as the table has buckets, so it waits for a quarter of that many
 * counted (a full share of real) bad landings, which pays for it. The count restarts at every attempt,
 * so a refit that cannot help is not retried on every landing.
 */
static int count_bad(zloc_tab_t *tab, uint64_t r, uint64_t at)
{
    if (r % 4) return 0;
    uint32_t n = __atomic_add_fetch(&tab->bad, 1, __ATOMIC_RELAXED);
    if (n < at) return 0;
    SP_WR(tab->bad, 0);
    return 1;
}

static int lock_struct(hint_zloc_t *h)
{
    uint32_t zero = 0;
    if (SP_RD(h->building)) return 0;                       /* a failed CAS would still take the line */
    return __atomic_compare_exchange_n(&h->building, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void unlock_struct(hint_zloc_t *h) { __atomic_store_n(&h->building, 0, __ATOMIC_RELEASE); }

static __thread uint32_t zloc_tl;                    /* per-thread sampling of hits while there is duty */

/* the sampled operation's share of the work everything waits for: the seed, or a relay step. Holding h->building. */
static void duty(hint_zloc_t *h, struct sp *t)
{
    zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    zloc_relay_t *r = &h->relay;
    if (!top) {
        if (SP_RD(h->want)) { SP_WR(h->want, 0); hint_zloc_build(h, t); }
    } else if (r->kind == ZLOC_COPY) {
        copy_step(h, t, SP_ZLOC_RELAY_STEP);
    } else if (r->kind == ZLOC_FIT) {
        fit_step(h, t, SP_ZLOC_RELAY_STEP);
    } else if (SP_RD(h->grow)) {
        SP_WR(h->grow, 0);
        if (SP_RD(h->leaves) > 2 * SP_RD(h->built_leaves) + 16) fit_start(h, 1, 0, 0, 0, 0, 0);
    }
    SP_WR(h->duty, (uint32_t)(!h->cur ? SP_RD(h->want) : r->kind != ZLOC_IDLE || SP_RD(h->grow)));
}

void hint_zloc_feedback_slow(hint_zloc_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (SP_RD(h->frozen)) return;
    int hit = o->outcome == SP_OBS_HIT;
    if (SP_RD(h->duty) && (!hit || ++zloc_tl % SP_ZLOC_RELAY_EVERY == 0) && lock_struct(h)) {
        duty(h, t);
        unlock_struct(h);
    }
    if (hit) return;                                        /* (a hit through an internal node: the entry names a recycled leaf) */
    zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!top) return;
    int side;
    uint64_t kp = zloc_proj_side(zloc_lens(top), key, &side), r = zloc_rnd(h);
    if (side) {                                             /* outside the lens: are there keys out there? then fit it again */
        hint_node_t ln;
        int s2a, s2b;
        if (count_bad(top, r, 16) && o->leaf && sp_node_read(t, o->leaf, &ln) && ln.level == 0 && ln.num &&
            (zloc_proj_side(zloc_lens(top), ln.first, &s2a), zloc_proj_side(zloc_lens(top), ln.last, &s2b), s2a || s2b) &&
            lock_struct(h)) {
            if (h->relay.kind == ZLOC_IDLE && __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE) == top) fit_start(h, 1, 0, 0, 0, 0, 0);
            unlock_struct(h);
        }
        return;
    }
    if (kp >= top->base && ((kp - top->base) >> top->shift) >= top->nb) {          /* above the top table */
        if (count_bad(top, r, 16) && lock_struct(h)) {
            if (h->relay.kind == ZLOC_IDLE && __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE) == top) {
                /* twice the buckets, unless that is already 4 times what the leaves call for (keys that leap
                   over voids): then the whole tree is fitted again, by relay, which also compacts */
                if (top->nb > 4 * SP_ZLOC_BPL * SP_RD(h->leaves) + 64) fit_start(h, 1, 0, 0, 0, 0, 0);
                else copy_start(h, top, 1);
            }
            unlock_struct(h);
        }
        return;
    }
    where_t w;
    if (!locate_at(top, kp, &w)) return;
    int bad = o->outcome == SP_OBS_FALLBACK || (o->outcome == SP_OBS_WALKED && o->hops >= 2);
    if (o->leaf && !w.above) repair(h, t, top, key, o->leaf);
    if (!bad) return;
    if (!w.above) {                                         /* a crowded leaf-pair bucket: a table of its own */
        if (lock_struct(h)) {
            if (h->relay.kind != ZLOC_COPY && !fit_target(h, w.s, w.tab->depth)) {   /* a copy moves sub-tables: wait */
                uint64_t old = SP_RD_ACQ(w.tab->e[w.b]);
                if (!hent_is_sub(old) && fit_bucket(h, top, w.tab, w.b, w.s, old, node_from_index(hent_e_leaf(old)), t) &&
                    h->relay.kind == ZLOC_IDLE)
                    fit_start(h, 0, w.s, bucket_end(w.s, w.tab->shift), w.tab->depth, w.tab->shift, 0);
            }
            unlock_struct(h);
        }
        return;
    }
    /* above a sub-table's fitted range (it has grown at the end): once enough of these came, it is fitted again
       to the leaves of its parent bucket, at once if they are few, else by relay */
    if (w.par && count_bad(w.tab, r, w.tab->nb / 4 < 8 ? 8 : w.tab->nb / 4) && lock_struct(h)) {
        uint64_t old = SP_RD_ACQ(w.par->e[w.pb]);
        if (h->relay.kind != ZLOC_COPY && hent_is_sub(old) && hent_sub_ptr(old) == w.tab && !fit_target(h, w.ps, w.par->depth)) {
            int big = w.tab->nb / SP_ZLOC_BPL > SP_ZLOC_DEEPEN_CAP / 2;
            uint8_t kb[SP_KEY_MAX_LEN];
            if ((big || fit_bucket(h, top, w.par, w.pb, w.ps, old, sp_node_cover(t, lens_key(zloc_lens(top), w.ps, kb), 0), t)) && h->relay.kind == ZLOC_IDLE)
                fit_start(h, 0, w.ps, bucket_end(w.ps, w.par->shift), w.par->depth, w.par->shift, old);
        }
        unlock_struct(h);
    }
}
