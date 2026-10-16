/*
 * feedback.c -- what operations report back (outside the tree's locks), and the share of the relay that
 * sampled operations take:
 *   repair   a landing that needed hops or was rejected: one CAS on the entry that served it.
 *   deepen   a landing that needed 2+ steps or gave up in a leaf-pair bucket that is crowded (SP_ZLOC_T or
 *            more leaves start inside it): the bucket becomes a table fitted to them (zloc_fit_bucket).
 *   refit    bad landings of a sub-table (keys above its fitted range) are counted, one in four (reader
 *            sampling); at a quarter of its bucket count, the sub-table is fitted again to the leaves of
 *            its parent bucket.
 *   above / outside the lens  keys above the top table start a copy relay (copy.c); keys outside the
 *            lens' prefix, or a top table far too wide for the leaves, a whole-tree fit (fit.c).
 *   duty     while a relay or the seed is pending, one sampled operation in SP_ZLOC_RELAY_EVERY takes
 *            h->building and does a step.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/* ---- helpers ---- */

/* h->building: one structural change at a time. Trying is a plain read first: a failed CAS would still take the line. */
static int building_trylock(hint_zloc_t *h)
{
    uint32_t zero = 0;
    if (SP_RD(h->building)) return 0;
    return __atomic_compare_exchange_n(&h->building, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void building_unlock(hint_zloc_t *h) { __atomic_store_n(&h->building, 0, __ATOMIC_RELEASE); }

static inline uint64_t zloc_rnd(hint_zloc_t *h)
{
    uint64_t s = SP_RD(h->rng);
    s = s ? s : 0x2545F4914F6CDD1Dull;
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    SP_WR(h->rng, s);
    return s;
}

/*
 * One sampled bad landing for `tab` (one in four is counted): is it time to act on it? `at` is its share:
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

/* ---- duty: the relay's steps ---- */

static __thread uint32_t zloc_tl;                    /* per-thread sampling of hits while there is duty */

/* the sampled operation's share of the work everything waits for: the seed, or a relay step. Holding h->building. */
static void duty(hint_zloc_t *h, struct sp *t)
{
    zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    zloc_relay_t *r = &h->relay;
    if (r->kind == ZLOC_COPY) {
        zloc_copy_step(h, t, ZLOC_ON(RELAY) ? SP_ZLOC_RELAY_STEP : __LONG_MAX__ / 2);
    } else if (r->kind == ZLOC_FIT) {
        zloc_fit_step(h, r, t, ZLOC_ON(RELAY) ? SP_ZLOC_RELAY_STEP : __LONG_MAX__ / 2);
    } else if (SP_RD(h->want_whole)) {
        SP_WR(h->want_whole, 0);
        if (!top) hint_zloc_build(h, t);                    /* the seed: small, in one go */
        else if (SP_RD(h->leaves) > 2 * SP_RD(h->built_leaves) + 16) zloc_fit_whole(h);   /* not done meanwhile */
    }
    SP_WR(h->duty, (uint32_t)(r->kind != ZLOC_IDLE || SP_RD(h->want_whole)));
}

/* ---- a bad landing, by where the key fell ---- */

/* the entry at w that served `key`, recomputed from the leaf the operation really ended on */
static void repair(hint_zloc_t *h, struct sp *t, zloc_tab_t *top, const where_t *w, node_t *leaf)
{
    zloc_tab_t *tab = w->tab;
    hint_node_t ln;
    if (!sp_node_read(t, leaf, &ln) || ln.level != 0) return;   /* changed since the operation: the next one repairs */
    HINT_TOUCH(&tab->e[w->b]);
    uint64_t old = SP_RD(tab->e[w->b]), lo = zloc_proj(top, ln.lo), nw;
    if (lo <= w->s) {
        nw = hent_make(w->s, tab->shift, idx_of(leaf), idx_of(ln.next), ln.next ? zloc_proj(top, ln.hi) : 0);
    } else {                                                /* the leaf starts inside the bucket: it is the `next` */
        nw = hent_make(w->s, tab->shift, hent_e_leaf(old), idx_of(leaf), lo);
    }
    if (nw != old && __atomic_compare_exchange_n(&tab->e[w->b], &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        __atomic_fetch_add(&h->repairs, 1, __ATOMIC_RELAXED);
}

/*
 * Whether SP_ZLOC_T or more leaves start inside the bucket [s, end): read from n (the entry's leaf), a few
 * leaves at most. A bad landing does not always mean a crowded bucket (a stale entry does it too), and a fit
 * costs a descent and a level-1 node's children before it can tell: this is the cheap way to say no.
 */
static int crowded(struct sp *t, const zloc_tab_t *top, uint64_t s, uint64_t end, node_t *n)
{
    hint_node_t ni;
    unsigned hops = 0, in = 0;
    for (; n; n = ni.next, hops++) {
        if (hops == 64 + SP_ZLOC_T || !sp_node_read(t, n, &ni) || ni.level != 0) return 0;
        uint64_t lo = zloc_proj(top, ni.lo);
        if (hops == 0 && lo > s) return 0;                  /* the entry names a leaf above the bucket: stale */
        if (lo >= end) return 0;
        if (lo > s && ++in >= SP_ZLOC_T) return 1;
    }
    return 0;
}

/* the key is outside the lens' prefix: if the leaf it reached holds such keys, the whole tree is fitted again */
static void outside_lens(hint_zloc_t *h, struct sp *t, zloc_tab_t *top, const hint_obs_t *o, uint64_t r)
{
    hint_node_t ln;
    int s1, s2;
    if (!count_bad(top, r, 16) || !o->leaf || !sp_node_read(t, o->leaf, &ln) || ln.level != 0 || !ln.num) return;
    zloc_proj_side(zloc_lens(top), ln.first, &s1);
    zloc_proj_side(zloc_lens(top), ln.last, &s2);
    if (!(s1 || s2) || !building_trylock(h)) return;
    if (h->relay.kind == ZLOC_IDLE && __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE) == top) zloc_fit_whole(h);
    building_unlock(h);
}

/*
 * The key is above the top table: it gets twice the buckets (a copy relay), unless that is already 4 times
 * what the leaves call for (keys that leap over voids): then the whole tree is fitted again, which also compacts.
 */
static void above_top(hint_zloc_t *h, zloc_tab_t *top, uint64_t r)
{
    if (!count_bad(top, r, 16) || !building_trylock(h)) return;
    if (h->relay.kind == ZLOC_IDLE && __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE) == top) {
        if (!ZLOC_ON(COPY) || top->nb > 4 * SP_ZLOC_BPL * SP_RD(h->leaves) + 64) zloc_fit_whole(h);
        else zloc_copy_start(h, top, 1);
    }
    building_unlock(h);
}

/* deepen: the leaf-pair bucket at w, if crowded, becomes a table of its own */
static void deepen(hint_zloc_t *h, struct sp *t, zloc_tab_t *top, const where_t *w)
{
    if (!building_trylock(h)) return;
    zloc_bucket_t bk = bucket_of(w->tab, w->b, 0);
    if (h->relay.kind != ZLOC_COPY && !zloc_fit_running(h, &bk)) {   /* a copy moves sub-tables: wait */
        uint64_t old = SP_RD_ACQ(w->tab->e[w->b]);
        if (!hent_is_sub(old) && (!ZLOC_ON(CROWDED) || crowded(t, top, bk.start, bk.end, node_from_index(hent_e_leaf(old)))))
            zloc_fit_bucket(h, t, bk, 0);
    }
    building_unlock(h);
}

/*
 * refit: the key is above the fitted range of the sub-table at w (it has grown at the end). Once enough of
 * these came, it is fitted again to the leaves of its parent bucket, at once if they are few, else by relay.
 */
static void refit(hint_zloc_t *h, struct sp *t, const where_t *w, uint64_t r)
{
    zloc_tab_t *sub = w->tab;
    if (!w->par || !count_bad(sub, r, sub->nb / 4 < 8 ? 8 : sub->nb / 4) || !building_trylock(h)) return;
    uint64_t old = SP_RD_ACQ(w->par->e[w->pb]);
    zloc_bucket_t bk = bucket_of(w->par, w->pb, old);
    if (h->relay.kind != ZLOC_COPY && hent_is_sub(old) && hent_sub_ptr(old) == sub && !zloc_fit_running(h, &bk))
        zloc_fit_bucket(h, t, bk, sub->nb / SP_ZLOC_BPL > SP_ZLOC_DEEPEN_CAP / 2);
    building_unlock(h);
}

/* ---- the slow path of hint_zloc_feedback (zloc.h): anything but a plain hit with no duty ---- */

void hint_zloc_feedback_slow(hint_zloc_t *h, struct sp *t, sp_key_t key, const hint_obs_t *o)
{
    if (SP_RD(h->frozen)) return;
    int hit = o->outcome == SP_OBS_HIT;
    if (SP_RD(h->duty) && (!hit || ++zloc_tl % SP_ZLOC_RELAY_EVERY == 0) && building_trylock(h)) {
        duty(h, t);
        building_unlock(h);
    }
    if (hit) return;                                        /* (a hit through an internal node: the entry names a recycled leaf) */
    zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!top) return;

    int side;
    uint64_t kp = zloc_proj_side(zloc_lens(top), key, &side), r = zloc_rnd(h);
    if (side) { outside_lens(h, t, top, o, r); return; }
    if (kp >= top->base && ((kp - top->base) >> top->shift) >= top->nb) { above_top(h, top, r); return; }

    where_t w;
    if (!locate(top, kp, &w)) return;
    if (o->leaf && !w.above && ZLOC_ON(REPAIR)) repair(h, t, top, &w, o->leaf);
    int bad = o->outcome == SP_OBS_FALLBACK || (o->outcome == SP_OBS_WALKED && o->hops >= 2);
    if (!bad) return;
    if (w.above) { if (ZLOC_ON(REFIT)) refit(h, t, &w, r); }
    else if (ZLOC_ON(DEEPEN)) deepen(h, t, top, &w);
}
