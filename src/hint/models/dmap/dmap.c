/* dmap.c -- building and maintaining the direct-mapped table; the design is in dmap.h */
#include <stdlib.h>
#include "hint/hint.h"
#include "hint/models/dmap/dmap.h"

static unsigned ceil_log2(uint64_t x) { return x <= 1 ? 0 : 64 - (unsigned)__builtin_clzll(x - 1); }

/* a node's number (0 for NULL) */
static inline uint32_t idx_of(node_t *n) { return n ? node_index(n) : 0; }

/* bucket and bucket start of a projected key; 0 if the key is outside the table */
static inline int bucket_of(const dmap_tab_t *tab, uint64_t kp, uint64_t *b, uint64_t *s)
{
    if (kp < tab->base) return 0;
    *b = (kp - tab->base) >> tab->shift;
    if (*b >= tab->nb) return 0;
    *s = tab->base + (*b << tab->shift);
    return 1;
}

/* ---- build ---- */

static void free_tab(void *p) { free(p); }

int hint_dmap_build(hint_dmap_t *h, struct sp *t)
{
    /* list the leaves; grow the buffer until the snapshot fits */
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
    size_t n = snap.n;
    if (!n || !snap.has_keys) {
        free(f);
        return -1;
    }

    /* cover [kmin, kmax] and a quarter more above, for keys that keep growing */
    uint64_t base = sp_key_proj(snap.kmin), kmax = sp_key_proj(snap.kmax);
    uint64_t span = kmax - base + 1;
    span = span + span / 4 < span ? UINT64_MAX : span + span / 4;

    /* about SP_DMAP_BPL buckets per leaf: nb is in (want/2, want] (+1) */
    uint64_t want = (uint64_t)1 << ceil_log2((uint64_t)n * SP_DMAP_BPL < 16 ? 16 : (uint64_t)n * SP_DMAP_BPL);
    unsigned lg_span = ceil_log2(span), lg_want = ceil_log2(want);
    unsigned shift = lg_span > lg_want ? lg_span - lg_want : 0;
    while (((span - 1) >> shift) + 1 > ((uint64_t)1 << 28)) shift++;      /* keep the table below 2 GB */
    uint64_t nb = ((span - 1) >> shift) + 1;

    dmap_tab_t *tab = aligned_alloc(SP_CACHE_LINE, (sizeof *tab + nb * sizeof tab->e[0] + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1));
    if (!tab) {
        free(f);
        return -1;
    }
    HINT_TOUCH_RANGE(tab, sizeof *tab + nb * sizeof tab->e[0]);   /* a new table is written in full */
    tab->base  = base;
    tab->nb    = nb;
    tab->shift = shift;

    size_t j = 0;                                   /* last leaf with lo <= s */
    for (uint64_t b = 0; b < nb; b++) {
        uint64_t s = base + (b << shift);
        while (j + 1 < n && sp_key_proj(f[j + 1].lo) <= s) j++;
        uint32_t next = j + 1 < n ? node_index(f[j + 1].leaf) : 0;
        uint64_t nf   = j + 1 < n ? sp_key_proj(f[j + 1].lo) : 0;
        tab->e[b] = dmap_make(s, shift, node_index(f[j].leaf), next, nf);
    }
    free(f);

    __atomic_store_n(&h->leaves, n, __ATOMIC_RELAXED);      /* a recount; events in flight make it approximate */
    __atomic_store_n(&h->range_miss, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&h->rebuilds, 1, __ATOMIC_RELAXED);
    dmap_tab_t *old = __atomic_exchange_n(&h->cur, tab, __ATOMIC_ACQ_REL);
    if (old) {
#if SP_FEAT_EBR
        ebr_retire(old, free_tab);                          /* operations in flight may still be reading it */
#else
        free_tab(old);                                      /* nothing runs concurrently in this configuration */
#endif
    }
    return 0;
}

/* ---- maintenance under locks (on_split / on_unlink) ---- */

/*
 * The buckets that start in [from, to) now belong to `owner`; `succ` (NULL at
 * the end) is the leaf that starts at `to`. At most SP_DMAP_SET_CAP entries are rewritten:
 * the locks are held, so the work is bounded. An entry we do not reach still
 * names a leaf with lo <= its bucket start, which is all a hint needs.
 */
static void fill(dmap_tab_t *tab, node_t *owner, uint64_t from, uint64_t to, node_t *succ)
{
    if (to <= tab->base) return;
    uint64_t w = (uint64_t)1 << tab->shift;
    uint64_t b = 0;
    if (from > tab->base) {
        uint64_t d = from - tab->base;
        if (d > UINT64_MAX - (w - 1)) return;
        b = (d + (w - 1)) >> tab->shift;                    /* first bucket starting at or after `from` */
    }
    uint32_t oi = idx_of(owner), si = idx_of(succ);
    uint64_t nf = succ ? to : 0;
    for (unsigned k = 0; b < tab->nb && k < SP_DMAP_SET_CAP; b++, k++) {
        uint64_t s = tab->base + (b << tab->shift);
        if (s >= to) break;
        HINT_TOUCH(&tab->e[b]);
        SP_WR(tab->e[b], dmap_make(s, tab->shift, oi, si, nf));
    }
}

static inline void swap_entry(dmap_tab_t *tab, uint64_t b, uint64_t old, uint64_t nw)
{
    if (nw != old) __atomic_compare_exchange_n(&tab->e[b], &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

void hint_dmap_on_split(hint_dmap_t *h, const hint_split_t *ev)
{
    node_t *left = ev->left, *right = ev->right;
    uint64_t leaves = __atomic_add_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    dmap_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (tab) {
        uint64_t rl = sp_key_proj(ev->right_lo), b, s;
        fill(tab, right, rl, sp_key_proj(ev->right_hi), ev->succ);

        /* the bucket that contains right_lo but starts before it: its `next` is now `right` */
        if (bucket_of(tab, rl, &b, &s)) {
            if (s < rl) {
                HINT_TOUCH(&tab->e[b]);
                uint64_t old = SP_RD(tab->e[b]), ll = sp_key_proj(ev->left_lo);
                uint32_t li = idx_of(left);
                uint32_t leaf = ll <= s ? li : dmap_e_leaf(old);
                if (ll > s && dmap_e_next(old) == li)
                    ;                                       /* `left` starts inside this bucket and already serves keys >= its start */
                else
                    swap_entry(tab, b, old, dmap_make(s, tab->shift, leaf, idx_of(right), rl));
            }
        } else {
            __atomic_add_fetch(&h->range_miss, 1, __ATOMIC_RELAXED);
        }
    }

    int want = tab ? (leaves * SP_DMAP_BPL > 2 * tab->nb ||
                      __atomic_load_n(&h->range_miss, __ATOMIC_RELAXED) > leaves / 256 + 8)
                   : leaves >= SP_DMAP_MIN_LEAVES;
    if (want) SP_WR(h->want, 1);
}

void hint_dmap_on_unlink(hint_dmap_t *h, const hint_unlink_t *ev)
{
    __atomic_sub_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    dmap_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!tab) return;
    uint64_t dl = sp_key_proj(ev->dead_lo), dh = sp_key_proj(ev->dead_hi), b, s;
    node_t *succ = ev->succ;
    fill(tab, ev->left, dl, dh, succ);

    /* the bucket that starts before dead_lo and named `dead` as its `next` */
    if (bucket_of(tab, dl, &b, &s) && s < dl) {
        HINT_TOUCH(&tab->e[b]);
        uint64_t old = SP_RD(tab->e[b]);
        if (dmap_e_next(old) == idx_of(ev->dead))
            swap_entry(tab, b, old, dmap_make(s, tab->shift, dmap_e_leaf(old), idx_of(succ), succ ? dh : 0));
    }
}

/* ---- feedback (outside locks) ---- */

/* the entry for the bucket of `key`, recomputed from the leaf the operation really ended on */
static void repair(hint_dmap_t *h, struct sp *t, dmap_tab_t *tab, sp_key_t key, node_t *leaf)
{
    uint64_t b, s;
    hint_node_t ln;
    if (!bucket_of(tab, sp_key_proj(key), &b, &s)) return;
    if (!sp_node_read(t, leaf, &ln) || ln.level != 0) return;   /* changed since the operation: the next one repairs */
    HINT_TOUCH(&tab->e[b]);
    uint64_t old = SP_RD(tab->e[b]), lo = sp_key_proj(ln.lo), nw;
    if (lo <= s) {
        nw = dmap_make(s, tab->shift, idx_of(leaf), idx_of(ln.next), ln.next ? sp_key_proj(ln.hi) : 0);
    } else {                                                /* the leaf starts inside the bucket: it is the `next` */
        nw = dmap_make(s, tab->shift, dmap_e_leaf(old), idx_of(leaf), lo);
    }
    if (nw != old && __atomic_compare_exchange_n(&tab->e[b], &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        __atomic_fetch_add(&h->repairs, 1, __ATOMIC_RELAXED);
}

void hint_dmap_feedback_slow(hint_dmap_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (SP_RD(h->frozen)) return;
    if (SP_RD(h->want)) {
        uint32_t zero = 0;
        if (__atomic_compare_exchange_n(&h->building, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            SP_WR(h->want, 0);
            hint_dmap_build(h, t);
            __atomic_store_n(&h->building, 0, __ATOMIC_RELEASE);
            return;                                         /* the new table already reflects this operation's leaf */
        }
    }
    if ((o->outcome == SP_OBS_HIT && !o->level) || !o->leaf) return;
    dmap_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (tab) repair(h, t, tab, key, o->leaf);
}
