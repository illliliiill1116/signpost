/*
 * fit.c -- the fit relay: a table fitted to the leaves of a key range, the whole tree (the seed; once it
 * has doubled since the top table was fitted, or its top table has run far ahead of it, or keys fall
 * outside the lens) or one bucket (deepen and refit, feedback.c). The leaves are listed through the
 * level-1 nodes above them (sp_node_kids: one read per hundred leaves or so), a few nodes per step, the
 * walk resuming each step from a fresh descent to the key it had reached; the whole tree's range also
 * needs its smallest and largest key (sp_node_read of the first and last leaves that hold keys), and its
 * lens (tab.h). Then the tables are built a few buckets per step (build.c), privately, and published with
 * one CAS: the top table by replacing h->cur, a bucket by locating it again from h->cur (what was there
 * may have changed meanwhile; then the work is dropped). Nothing is shared with the live tables, so
 * deepen and refit go on meanwhile (not on the relay's own bucket). A bucket's fit is first run at once,
 * up to SP_ZLOC_FIT_NOW units; only a big one goes on as the relay.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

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

void zloc_relay_drop(zloc_relay_t *r)
{
    if (r->kind == ZLOC_COPY) free(r->dst);                 /* alone: the sub-tables it holds still belong to src */
    zb_drop(&r->b, 0);
    free(r->trees);
    memset(r, 0, sizeof *r);
}

void hint_zloc_relay_abandon(hint_zloc_t *h) { zloc_relay_drop(&h->relay); }

/*
 * A fit in r of the whole tree (whole: replaces the top table), or of the bucket [rs, re) of a table at
 * depth pd and width 2^psh whose entry is `was` if a sub-table (else 0). Holding h->building; r is
 * h->relay (no relay running) or a fit made at once (fit_bucket).
 */
static void fit_init(hint_zloc_t *h, zloc_relay_t *r, int whole, uint64_t rs, uint64_t re, unsigned pd, unsigned psh, uint64_t was)
{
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
}

/* the same as the relay: sampled operations take steps */
void zloc_fit_start(hint_zloc_t *h, int whole, uint64_t rs, uint64_t re, unsigned pd, unsigned psh, uint64_t was)
{
    fit_init(h, &h->relay, whole, rs, re, pd, psh, was);
    SP_WR(h->duty, 1);
}

int zloc_fit_target(const hint_zloc_t *h, uint64_t s, unsigned depth)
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
static int fit_walk(zloc_relay_t *r, struct sp *t, long *budget)
{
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
                if (!b->n && zb_fence(b, kids[i].leaf, 0)) return -1;
                b->f[0] = (hint_fence_t){.lo = SP_KEY_MIN, .leaf = kids[i].leaf};
                continue;
            }
            if (lp <= (b->n == 1 ? r->rs : b->fp[b->n - 1])) continue;          /* out of order: read across a change */
            if (zb_fence(b, kids[i].leaf, lp)) return -1;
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
static int fit_setup(zloc_relay_t *r)
{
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

static void fit_publish(hint_zloc_t *h, zloc_relay_t *r)
{
    zloc_build_t *b = &r->b;
    int ok = 0;
    if (r->whole) {
        zloc_tab_t *exp = r->src;
        if (__atomic_compare_exchange_n(&h->cur, &exp, b->root, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            ok = 1;
            if (exp) zloc_retire_tree(exp);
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
                    zloc_retire_tree(hent_sub_ptr(old));
                    __atomic_fetch_add(&h->refits, 1, __ATOMIC_RELAXED);
                } else {
                    __atomic_fetch_add(&h->deepened, 1, __ATOMIC_RELAXED);
                }
            }
        }
    }
    if (ok && r == &h->relay) __atomic_fetch_add(&h->relays, 1, __ATOMIC_RELAXED);
    if (ok) zb_drop(b, 1);                                  /* the tables are the hierarchy's now */
    zloc_relay_drop(r);
}

/* a share of a fit relay, about `budget` units; returns 1 if it made progress */
int zloc_fit_step(hint_zloc_t *h, zloc_relay_t *r, struct sp *t, long budget)
{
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
            int rc = fit_walk(r, t, &budget);
            if (rc < 0) { zloc_relay_drop(r); return 1; }
            if (!rc) return b->n != had;
            if (!b->n) { zloc_relay_drop(r); return 1; }
            r->phase = r->whole ? ZLOC_KMIN : ZLOC_BUILD;
            r->at = 0;
            if (!r->whole && fit_setup(r)) { zloc_relay_drop(r); return 1; }
            break;
        }
        case ZLOC_KMIN:                                     /* the first leaf that holds keys (below a window: many do not) */
            for (; r->at < b->n && budget > 0; r->at++, budget -= 64)
                if (sp_node_read(t, b->f[r->at].leaf, &nn) && nn.level == 0 && nn.num) break;
            if (r->at == b->n) { zloc_relay_drop(r); return 1; }  /* no keys at all */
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
            if (fit_setup(r)) { zloc_relay_drop(r); return 1; }
            break;
        case ZLOC_BUILD: {
            int rc = zb_step(b, &budget);
            if (rc < 0) { zloc_relay_drop(r); return 1; }
            if (rc) fit_publish(h, r);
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
    zloc_fit_start(h, 1, 0, 0, 0, 0, 0);
    for (int idle = 0; h->relay.kind == ZLOC_FIT && idle < 1000; )
        idle = zloc_fit_step(h, &h->relay, t, __LONG_MAX__ / 2) ? 0 : idle + 1;    /* a node being written: try again */
    if (h->relay.kind) hint_zloc_relay_abandon(h);
    if (__atomic_load_n(&h->cur, __ATOMIC_ACQUIRE) == before) return -1;
    __atomic_fetch_add(&h->rebuilds, 1, __ATOMIC_RELAXED);
    SP_WR(h->refit, 0);
    return 0;
}

/* the work a fit done at once may take: SP_ZLOC_DEEPEN_CAP leaves, walked at ~4 units each and built at up to ~4 buckets of ~3, with room to spare */
#define SP_ZLOC_FIT_NOW (32L * SP_ZLOC_DEEPEN_CAP)

/*
 * Fit the bucket starting at s of a table at depth `depth` and width 2^shift (a crowded leaf pair: deepen;
 * a sub-table `was` outgrown: refit). Done at once, as far as SP_ZLOC_FIT_NOW units take it; a fit that
 * needs more (or `big`, known to) goes on as the relay, if none is running. Holding h->building.
 */
void zloc_fit_bucket(hint_zloc_t *h, struct sp *t, uint64_t s, unsigned depth, unsigned shift, uint64_t was, int big)
{
    if (depth >= SP_ZLOC_MAXDEPTH) return;
    uint64_t end = bucket_end(s, shift);
    if (!big) {
        zloc_relay_t L;
        fit_init(h, &L, 0, s, end, depth, shift, was);
        zloc_fit_step(h, &L, t, SP_ZLOC_FIT_NOW);
        if (L.kind == ZLOC_IDLE) return;                    /* published, or nothing to fit */
        /* only a fit that is big goes on as the relay; one that stopped at a node being written (a hot end of the
           tree) is dropped: handing it on keeps every thread's sampled operations at the relay's lock */
        if (h->relay.kind != ZLOC_IDLE || L.b.n < SP_ZLOC_DEEPEN_CAP / 2) { zloc_relay_drop(&L); return; }
        h->relay = L;                                       /* the rest by relay */
        h->relay.b.lens = &h->relay.lens;
        SP_WR(h->duty, 1);
        return;
    }
    if (h->relay.kind == ZLOC_IDLE) zloc_fit_start(h, 0, s, end, depth, shift, was);
}
