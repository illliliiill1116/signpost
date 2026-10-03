/* pfx.c -- learning, admission and growth of the prefix model; the design is in pfx.h */
#include <stdlib.h>
#include "hint/hint.h"
#include "hint/models/pfx/pfx.h"

__thread pfx_tl_t pfx_tl;

static unsigned ceil_log2(uint64_t x) { return x <= 1 ? 0 : 64 - (unsigned)__builtin_clzll(x - 1); }
static uint64_t pow2_at_least(uint64_t x, uint64_t lo) { x = x < lo ? lo : x; return (uint64_t)1 << ceil_log2(x); }
static inline uint32_t idx_of(node_t *n) { return n ? node_index(n) : 0; }

/* ---- arrays ---- */

static size_t coarse_bytes(uint64_t nb) { return (sizeof(pfx_coarse_t) + nb * 9 + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1); }
static size_t fine_bytes(uint64_t sets)  { return sizeof(pfx_fine_t) + sets * (PFX_WAYS * sizeof(pfx_way_t) + PFX_WAYS); }

static pfx_coarse_t *coarse_new(uint64_t base, uint64_t nb, unsigned shift)
{
    size_t bytes = coarse_bytes(nb);
    pfx_coarse_t *c = aligned_alloc(SP_CACHE_LINE, bytes);
    if (!c) return NULL;
    HINT_TOUCH_RANGE(c, bytes);                         /* written in full */
    memset(c, 0, bytes);
    c->base  = base;
    c->nb    = nb;
    c->shift = shift;
    c->fs    = (uint8_t *)&c->e[nb];
    return c;
}

static pfx_fine_t *fine_new(uint64_t sets)
{
    size_t bytes = fine_bytes(sets);
    pfx_fine_t *f = aligned_alloc(SP_CACHE_LINE, (bytes + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1));
    if (!f) return NULL;
    HINT_TOUCH_RANGE(f, bytes);
    memset(f, 0, bytes);
    f->mask = sets - 1;
    f->val  = (uint8_t *)&f->w[sets * PFX_WAYS];
    return f;
}

static void retire(void *p)
{
    if (!p) return;
#if SP_FEAT_EBR
    ebr_retire(p, free);
#else
    free(p);
#endif
}

void hint_pfx_free(hint_pfx_t *h)
{
    free(h->coarse);
    free(h->fine);
    h->coarse = NULL;
    h->fine = NULL;
}

/* ---- entries ---- */

/*
 * The entry (entry.h) for the range starting at s, width 2^w, recomputed from node n (read as nn), a
 * node that covered some key of the range: n itself if it holds s, else it becomes the `next` of the
 * old entry. Never names a node above s in the `leaf` field.
 */
static uint64_t entry_from(uint64_t old, uint64_t s, unsigned w, node_t *n, hint_node_t nn)
{
    uint64_t lo = sp_key_proj(nn.lo);
    if (lo <= s)
        return hent_make(s, w, idx_of(n), idx_of(nn.next), nn.next ? sp_key_proj(nn.hi) : 0);
    return hent_make(s, w, hent_e_leaf(old), idx_of(n), lo);
}

static int cas_entry(uint64_t *p, uint64_t old, uint64_t nw)
{
    return nw != old && __atomic_compare_exchange_n(p, &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

/* the prefix width for buckets of width 2^shift: about one leaf per prefix (a bucket holds about SP_PFX_LPB leaves) */
static unsigned first_width(unsigned shift)
{
    unsigned d = ceil_log2(SP_PFX_LPB);
    unsigned w = shift > d ? shift - d : 0;
    return w < PFX_FS_MIN ? (shift > PFX_FS_MIN ? PFX_FS_MIN : 0) : w;
}

/* ---- events (locks held): counting only ---- */

static void see_key(hint_pfx_t *h, uint64_t x)          /* racy min / max: a lost update only delays growth */
{
    if (x < SP_RD(h->kmin)) SP_WR(h->kmin, x);
    if (x > SP_RD(h->kmax)) SP_WR(h->kmax, x);
}

void hint_pfx_on_split(hint_pfx_t *h, const hint_split_t *ev)
{
    uint64_t n = __atomic_add_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    see_key(h, sp_key_proj(ev->right_lo));
    if (n >= SP_RD(h->grow_at)) SP_WR(h->want, 1);
}

void hint_pfx_on_unlink(hint_pfx_t *h, const hint_unlink_t *ev)
{
    (void)ev;
    __atomic_sub_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
}

/* ---- growth (single flight, by the reader that notices) ---- */

/*
 * A new grid over [lo, hi] with nb buckets, filled from the old one: bucket j takes the node the old
 * grid would pick for its start (lo <= old bucket start <= new start), or nothing below the old range.
 * Prefix widths: the leaves have grown denser since the old grid, so a bucket that had prefixes gets the
 * width the new grid calls for, or the old one if that was narrower still (a crowded region narrowed it).
 * Crowded marks do not carry over (the buckets are new).
 */
static pfx_coarse_t *regrid(const pfx_coarse_t *old, uint64_t lo, uint64_t hi, uint64_t nb)
{
    uint64_t span = hi - lo;
    unsigned shift = ceil_log2(span / nb + 1);
    pfx_coarse_t *c = coarse_new(lo, nb, shift);
    if (!c || !old) return c;
    HINT_TOUCH_RANGE(old, coarse_bytes(old->nb));
    for (uint64_t j = 0; j < nb; j++) {
        uint64_t s = lo + (j << shift);
        if (s < old->base) continue;
        uint64_t i = (s - old->base) >> old->shift;
        if (i >= old->nb) i = old->nb - 1;
        uint32_t n = hent_pick(old->base + (i << old->shift), old->shift, SP_RD(old->e[i]), s);
        c->e[j] = hent_make(s, shift, n, 0, 0);
        unsigned fs = SP_RD(old->fs[i]) & PFX_FS_MASK, w = first_width(shift);
        c->fs[j] = fs && w ? (uint8_t)(fs < w ? fs : w) : 0;
    }
    return c;
}

/* the fine entries of the old table, in a bigger one (a full set drops what does not fit) */
static pfx_fine_t *rehash(const pfx_fine_t *old, uint64_t sets)
{
    pfx_fine_t *f = fine_new(sets);
    if (!f || !old) return f;
    HINT_TOUCH_RANGE(old, fine_bytes(old->mask + 1));
    for (uint64_t k = 0; k < (old->mask + 1) * PFX_WAYS; k++) {
        uint64_t tag = SP_RD(old->w[k].tag);
        if (!tag) continue;
        uint64_t set = (pfx_hash(tag) & f->mask) * PFX_WAYS;
        for (int i = 0; i < PFX_WAYS; i++) {
            if (f->w[set + i].tag) continue;
            f->w[set + i].tag = tag;
            f->w[set + i].e   = SP_RD(old->w[k].e);
            f->val[set + i]   = SP_RD(old->val[k]);
            break;
        }
    }
    return f;
}

static void grow(hint_pfx_t *h)
{
    uint64_t leaves = SP_RD(h->leaves), kmin = SP_RD(h->kmin), kmax = SP_RD(h->kmax);
    if (leaves < SP_PFX_MIN_LEAVES || kmin > kmax) return;
    pfx_coarse_t *oc = h->coarse;
    pfx_fine_t   *of = h->fine;
    uint64_t nb = pow2_at_least(leaves / SP_PFX_LPB, 16), sets = pow2_at_least(leaves / SP_PFX_LPS, 4);

    /* the range: the keys seen, and room above for keys that keep growing (from the keys, never from the
       old grid's end, or the room would compound with every grid) */
    uint64_t lo = kmin, hi = kmax;
    hi = hi + (hi - lo) / 4 < hi ? UINT64_MAX : hi + (hi - lo) / 4;

    int regrid_c = !oc || nb > oc->nb || lo < oc->base || SP_RD(h->range_miss) > oc->nb / 8 + 8;
    pfx_coarse_t *nc = regrid_c ? regrid(oc, lo, hi, oc && oc->nb > nb ? oc->nb : nb) : oc;
    pfx_fine_t   *nf = !of || sets > of->mask + 1 ? rehash(of, sets) : of;
    if (!nc || !nf) {                                   /* out of memory: keep what there is */
        if (nc != oc) free(nc);
        if (nf != of) free(nf);
        return;
    }
    if (nf != of) {
        __atomic_store_n(&h->fine, nf, __ATOMIC_RELEASE);
        retire(of);
    }
    if (nc != oc) {
        __atomic_store_n(&h->coarse, nc, __ATOMIC_RELEASE);
        retire(oc);
        SP_WR(h->range_miss, 0);
        __atomic_fetch_add(&h->grids, 1, __ATOMIC_RELAXED);
    }
    SP_WR(h->bytes, coarse_bytes(nc->nb) + fine_bytes(nf->mask + 1));
    /* next growth when either array is half the size the leaves call for */
    uint64_t at_c = nc->nb * SP_PFX_LPB * 2, at_f = (nf->mask + 1) * SP_PFX_LPS * 2;
    SP_WR(h->grow_at, at_c < at_f ? at_c : at_f);
}

static void maintain(hint_pfx_t *h)
{
    uint32_t zero = 0;
    if (!__atomic_compare_exchange_n(&h->building, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    SP_WR(h->want, 0);
    grow(h);
    __atomic_store_n(&h->building, 0, __ATOMIC_RELEASE);
}

/* ---- learning (outside locks) ---- */

/*
 * The coarse entry of bucket b, from the node one level above the leaves that the operation went through.
 * Returns 1 if the entry was wrong (and is now repaired), 0 if it already said what it should, -1 if the
 * node could not be read.
 */
static int coarse_learn(hint_pfx_t *h, struct sp *t, pfx_coarse_t *c, uint64_t b, node_t *above)
{
    hint_node_t an;
    if (!sp_node_read(t, above, &an)) return -1;
    uint64_t s = c->base + (b << c->shift);
    HINT_TOUCH(&c->e[b]);
    uint64_t old = SP_RD(c->e[b]), nw = entry_from(old, s, c->shift, above, an);
    if (nw == old) return 0;
    if (cas_entry(&c->e[b], old, nw)) __atomic_fetch_add(&h->repairs, 1, __ATOMIC_RELAXED);
    return 1;
}

/*
 * Offer the fine entry of key x (the leaf that covered it, and the node above for the part of the prefix
 * below the leaf). It replaces a way of a full set only when that way's value is 0; otherwise the offer
 * wears the least valued way down by one.
 */
static void admit(hint_pfx_t *h, struct sp *t, pfx_coarse_t *c, uint64_t b, uint64_t x, const hint_obs_t *o)
{
    pfx_fine_t *f = __atomic_load_n(&h->fine, __ATOMIC_ACQUIRE);
    if (!f) return;
    unsigned fb = SP_RD(c->fs[b]), fs = fb & PFX_FS_MASK;
    if (!fs) {
        fs = first_width(c->shift);
        if (!fs) return;
        SP_WR(c->fs[b], (uint8_t)(fb | fs));
    }
    hint_node_t ln, an;
    if (!sp_node_read(t, o->leaf, &ln) || ln.level != 0) return;
    uint64_t s = x & ~pfx_mask(fs), tag = s | fs, start = 0;
    if (o->above && sp_node_read(t, o->above, &an) && sp_key_proj(an.lo) <= s)
        start = hent_make(s, fs, idx_of(o->above), 0, 0);        /* for the keys of the prefix below the leaf */
    uint64_t e = entry_from(start, s, fs, o->leaf, ln);

    uint64_t set = (pfx_hash(tag) & f->mask) * PFX_WAYS;
    pfx_way_t *w = &f->w[set];
    uint8_t *v = &f->val[set];
    HINT_TOUCH_RANGE(w, PFX_WAYS * sizeof *w);
    HINT_TOUCH_PAR(v);
    int victim = 0;
    for (int i = 0; i < PFX_WAYS; i++) {
        uint64_t wt = SP_RD(w[i].tag);
        if (wt == tag) {                                /* already there (another thread, or stale): refresh it */
            SP_WR(w[i].e, e);
            return;
        }
        if (!wt) { victim = i; goto take; }
        if (SP_RD(v[i]) < SP_RD(v[victim])) victim = i;
    }
    if (SP_RD(v[victim])) {                             /* the least valued way still has credit: wear it down */
        SP_WR(v[victim], (uint8_t)(SP_RD(v[victim]) - 1));
        return;
    }
take:
    /* readers check the tag before they use the entry: hide the way while it changes (a torn read is
       still only a hint, but this keeps them rare) */
    SP_WR(w[victim].tag, 0);
    SP_WR(w[victim].e, e);
    SP_WR(v[victim], 1);
    __atomic_store_n(&w[victim].tag, tag, __ATOMIC_RELEASE);
    __atomic_fetch_add(&h->admits, 1, __ATOMIC_RELAXED);
}

/* a fine entry that needed a step or failed: recompute it from the leaf the operation ended on (returns as coarse_learn) */
static int fine_repair(hint_pfx_t *h, struct sp *t, pfx_way_t *w, node_t *leaf)
{
    uint64_t tag = SP_RD_ACQ(w->tag);
    hint_node_t ln;
    if (!tag || !sp_node_read(t, leaf, &ln) || ln.level != 0) return -1;
    unsigned fs = tag & PFX_FS_MASK;
    uint64_t s = tag & ~(uint64_t)PFX_FS_MASK;
    HINT_TOUCH(&w->e);
    uint64_t old = SP_RD(w->e), nw = entry_from(old, s, fs, leaf, ln);
    if (nw == old) return 0;
    if (SP_RD(w->tag) == tag && cas_entry(&w->e, old, nw)) __atomic_fetch_add(&h->repairs, 1, __ATOMIC_RELAXED);
    return 1;
}

void hint_pfx_feedback_slow(hint_pfx_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (SP_RD(h->frozen)) return;
    if (SP_RD(h->want)) maintain(h);
    pfx_coarse_t *c = __atomic_load_n(&h->coarse, __ATOMIC_ACQUIRE);
    if (!c) return;
    uint64_t x = sp_key_proj(key), r = pfx_rnd();
    if (x < c->base) {                                  /* below the range: grow downwards when it keeps happening */
        if (r % 16 == 0) { see_key(h, x); SP_WR(h->want, 1); }
        return;
    }
    uint64_t b = (x - c->base) >> c->shift;
    if (b >= c->nb) {
        b = c->nb - 1;
        if (r % 16 == 0) {
            see_key(h, x);
            if (__atomic_add_fetch(&h->range_miss, 1, __ATOMIC_RELAXED) > c->nb / 8 + 8) SP_WR(h->want, 1);
        }
    }
    /* what the landing used, if the record is this operation's and the arrays are the same */
    int kind = pfx_tl.key == sp_key_proj(key) && pfx_tl.coarse == c && pfx_tl.b == b ? pfx_tl.kind : PFX_NONE;
    if (kind == PFX_FINE && pfx_tl.fine != __atomic_load_n(&h->fine, __ATOMIC_ACQUIRE)) kind = PFX_FINE_MISS;

    /*
     * The one-way switches (narrowing a bucket's prefixes, marking it crowded) fire only when the entry was
     * already right and the landing still walked 2+ steps: the range really holds too many nodes. A stale
     * entry (the nodes split since) is repaired instead; that is the common case while the tree grows.
     */
    int far = o->hops >= 2 || o->outcome == SP_OBS_FALLBACK;     /* (a fallback reports no hops) */
    if (kind == PFX_FINE) {
        if (o->outcome == SP_OBS_HIT && !o->level) return;
        int changed = o->leaf ? fine_repair(h, t, pfx_tl.way, o->leaf) : -1;
        if (changed == 0 && far) {                      /* the prefix spans several leaves */
            unsigned fb = SP_RD(c->fs[b]), fs = fb & PFX_FS_MASK;
            if (fs >= PFX_FS_MIN + 2) SP_WR(c->fs[b], (uint8_t)((fb & ~PFX_FS_MASK) | (fs - 2)));
        }
        return;
    }

    /* the coarse entry (or none) served it */
    int perfect = kind != PFX_NONE && o->outcome == SP_OBS_HIT && o->hops == 0;
    if (!perfect && o->above) {
        int changed = coarse_learn(h, t, c, b, o->above);
        unsigned fb = SP_RD(c->fs[b]);
        if (changed == 1 && (fb & PFX_CROWDED))         /* it was stale, not crowded: try it again */
            SP_WR(c->fs[b], (uint8_t)(fb & ~PFX_CROWDED));
        else if (changed == 0 && kind != PFX_NONE && far && !(fb & PFX_CROWDED))
            SP_WR(c->fs[b], (uint8_t)(fb | PFX_CROWDED));                   /* the bucket holds too many nodes of that level */
    }
    if (o->leaf && r % SP_PFX_ADMIT == 1) admit(h, t, c, b, x, o);
}
