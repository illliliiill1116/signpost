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
 *
 *   whole tree:  PROBE (the lens) -> WALK (the fences) -> KMIN, KMAX (the range) -> BUILD -> publish
 *   a bucket:                        WALK               ->                          BUILD -> publish
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/* ---- the lens of a whole-tree fit ---- */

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
    if (!ZLOC_ON(LENS)) return;                              /* (ablation: no lens) */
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

/* ---- starting and dropping ---- */

void zloc_relay_drop(zloc_relay_t *r)
{
    if (r->kind == ZLOC_COPY) free(r->copy.dst);            /* alone: the sub-tables it holds still belong to src */
    build_drop(&r->fit.build, 0);
    free(r->copy.trees);
    memset(r, 0, sizeof *r);
}

void hint_zloc_relay_abandon(hint_zloc_t *h) { zloc_relay_drop(&h->relay); }

/* a fit of the whole tree (bk NULL: replaces the top table) or of the bucket bk, in r. Holding h->building. */
static void fit_init(hint_zloc_t *h, zloc_relay_t *r, const zloc_bucket_t *bk)
{
    memset(r, 0, sizeof *r);
    zloc_fit_t *F = &r->fit;
    r->kind = ZLOC_FIT;
    F->build.lens = &F->lens;
    if (bk) {
        F->target = *bk;
        F->phase  = ZLOC_WALK;
        F->resume = bk->start;
        memcpy(&F->lens, zloc_lens(__atomic_load_n(&h->cur, __ATOMIC_ACQUIRE)), sizeof F->lens);
        return;
    }
    F->whole = 1;
    F->target = (zloc_bucket_t){.start = 0, .end = UINT64_MAX};
    F->phase = ZLOC_PROBE;
    r->src = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    size_t cap = SP_RD(h->leaves) + SP_RD(h->leaves) / 4 + 256;   /* room for every leaf at once: growing a big array copies it */
    F->build.fences = malloc(cap * sizeof *F->build.fences);
    F->build.fproj  = malloc(cap * sizeof *F->build.fproj);
    F->build.cap = F->build.fences && F->build.fproj ? cap : 0;
}

void zloc_fit_whole(hint_zloc_t *h)
{
    fit_init(h, &h->relay, NULL);
    SP_WR(h->duty, 1);
}

int zloc_fit_running(const hint_zloc_t *h, const zloc_bucket_t *bk)
{
    const zloc_relay_t *r = &h->relay;
    return r->kind == ZLOC_FIT && !r->fit.whole && r->fit.target.start == bk->start && r->fit.target.depth == bk->depth;
}

/* ---- the phases ---- */

/*
 * WALK: the leaves of the target through the level-1 nodes above them, from F->resume on. A step goes on
 * from the node where the last one stopped (level-1 nodes are never unlinked, but it is checked: it must
 * still start at F->resume), else from a fresh descent. 1: done; 0: more (or a node was being written: the
 * next step tries again); -1: out of memory or no level 1. Costs: a fence 4 units, a descent 64.
 */
static int fit_walk(zloc_fit_t *F, struct sp *t, long *budget)
{
    zloc_build_t *bd = &F->build;
    const uint64_t start = F->target.start, end = F->target.end;
    hint_fence_t kids[SP_CAP];
    hint_node_t self;
    node_t *P = F->walk;
    size_t m = P ? sp_node_kids(t, P, kids, SP_CAP, &self) : 0;
    uint8_t kb[SP_KEY_MAX_LEN];
    if (!m || self.level != 1 || zloc_proj_l(&F->lens, self.lo) != F->resume) {
        if (!(P = sp_node_cover(t, lens_key(&F->lens, F->resume, kb), 1))) return -1;
        *budget -= 64;
        m = 0;
    }
    while (*budget > 0) {
        if (!m && (!(m = sp_node_kids(t, P, kids, SP_CAP, &self)) || self.level != 1)) { F->walk = NULL; return 0; }
        *budget -= 16 + 4 * (long)m;
        for (size_t i = 0; i < m; i++) {
            uint64_t lp = zloc_proj_l(&F->lens, kids[i].lo);
            if (lp >= end) return 1;
            if (!bd->count || lp <= start) {                /* the leaf that holds start: the last one starting at or below it */
                if (!bd->count && build_add(bd, kids[i].leaf, 0)) return -1;
                bd->fences[0] = (hint_fence_t){.lo = SP_KEY_MIN, .leaf = kids[i].leaf};
                continue;
            }
            uint64_t prev = bd->count == 1 ? start : bd->fproj[bd->count - 1];
            if (lp <= prev) continue;                       /* out of order: read across a change */
            if (build_add(bd, kids[i].leaf, lp)) return -1;
        }
        uint64_t hp = zloc_proj_l(&F->lens, self.hi);
        if (!self.next || hp >= end) return 1;
        F->resume = hp;
        F->walk = P = self.next;
        m = 0;
    }
    return 0;
}

/* KMIN: the first fence whose leaf holds keys (below a window, many do not). 1 found, 0 more, -1 no keys at all. */
static int fit_kmin(zloc_fit_t *F, struct sp *t, long *budget)
{
    zloc_build_t *bd = &F->build;
    hint_node_t nn;
    for (; F->at < bd->count && *budget > 0; F->at++, *budget -= 64)
        if (sp_node_read(t, bd->fences[F->at].leaf, &nn) && nn.level == 0 && nn.num) {
            F->kmin = zloc_proj_l(&F->lens, nn.first);
            return 1;
        }
    return F->at == bd->count ? -1 : 0;
}

/* KMAX: the last fence whose leaf holds keys, going down from F->at. 1 found (or only the first leaf held keys), 0 more. */
static int fit_kmax(zloc_fit_t *F, struct sp *t, long *budget)
{
    hint_node_t nn;
    for (; F->at > 0 && *budget > 0; *budget -= 64) {
        F->at--;
        if (sp_node_read(t, F->build.fences[F->at].leaf, &nn) && nn.level == 0 && nn.num) {
            F->kmax = zloc_proj_l(&F->lens, nn.last);
            return 1;
        }
    }
    if (F->at > 0) return 0;
    F->kmax = F->kmin;
    return 1;
}

/* the top table's geometry: [kmin, kmax] and a quarter more for keys that keep growing. -1 out of memory. */
static int setup_whole(zloc_fit_t *F)
{
    zloc_build_t *bd = &F->build;
    uint64_t base = F->kmin, kmax = F->kmax < base ? base : F->kmax;
    uint64_t last = kmax + (kmax - base) / 4 < kmax ? UINT64_MAX : kmax + (kmax - base) / 4;
    return build_table(bd, base, last, bd->count, bd->fences[0].leaf, 0, 0, bd->count) ? 0 : -1;
}

/* a bucket's table: from its first leaf start inside to its last, a quarter more within the bucket. -1 if too few. */
static int setup_bucket(zloc_fit_t *F)
{
    zloc_build_t *bd = &F->build;
    if (bd->count < 1 + SP_ZLOC_T || bd->fproj[bd->count - 1] <= bd->fproj[1]) return -1;
    uint64_t first = bd->fproj[1], last = bd->fproj[bd->count - 1], room = (last - first) / 4;
    last = F->target.end - 1 - last < room ? F->target.end - 1 : last + room;
    return build_table(bd, first, last, bd->count - 1, bd->fences[0].leaf, F->target.depth + 1, 1, bd->count) ? 0 : -1;
}

/* ---- publishing ---- */

/* the entry of bucket bk, found from the top table again (NULL if the hierarchy no longer has it) */
static uint64_t *find_slot(zloc_tab_t *tab, const zloc_bucket_t *bk)
{
    uint64_t s = bk->start;
    while (tab) {
        if (s < tab->base) return NULL;
        uint64_t b = (s - tab->base) >> tab->shift;
        if (b >= tab->nb) return NULL;
        if (tab->depth == bk->depth) return tab->shift == bk->shift && zloc_bucket_start(tab, b) == s ? &tab->e[b] : NULL;
        uint64_t e = SP_RD_ACQ(tab->e[b]);
        if (!hent_is_sub(e)) return NULL;
        tab = hent_sub_ptr(e);
    }
    return NULL;
}

/* the new top table replaces r->src, unless the top table changed meanwhile */
static int publish_whole(hint_zloc_t *h, zloc_relay_t *r)
{
    zloc_build_t *bd = &r->fit.build;
    zloc_tab_t *exp = r->src;
    if (!__atomic_compare_exchange_n(&h->cur, &exp, bd->root, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 0;
    if (exp) zloc_retire_tree(exp);
    __atomic_store_n(&h->leaves, bd->count, __ATOMIC_RELAXED);         /* a recount; events in flight make it approximate */
    __atomic_store_n(&h->built_leaves, bd->count, __ATOMIC_RELAXED);
    return 1;
}

/* the new table becomes the target bucket's entry, unless the bucket changed meanwhile */
static int publish_bucket(hint_zloc_t *h, zloc_fit_t *F)
{
    zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    uint64_t *slot = top && lens_eq(zloc_lens(top), &F->lens) ? find_slot(top, &F->target) : NULL, e;
    if (!slot || !hent_make_sub(F->build.root, &e)) return 0;
    uint64_t old = SP_RD_ACQ(*slot);
    int same = F->target.was ? hent_is_sub(old) && old == F->target.was : !hent_is_sub(old);
    if (!same || !__atomic_compare_exchange_n(slot, &old, e, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;
    if (hent_is_sub(old)) {
        zloc_retire_tree(hent_sub_ptr(old));
        __atomic_fetch_add(&h->refits, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&h->deepened, 1, __ATOMIC_RELAXED);
    }
    return 1;
}

static void fit_publish(hint_zloc_t *h, zloc_relay_t *r)
{
    int ok = r->fit.whole ? publish_whole(h, r) : publish_bucket(h, &r->fit);
    if (ok && r == &h->relay) __atomic_fetch_add(&h->relays, 1, __ATOMIC_RELAXED);
    if (ok) build_drop(&r->fit.build, 1);                   /* the tables are the hierarchy's now */
    zloc_relay_drop(r);
}

/* ---- the steps ---- */

/* a share of the fit in r, about `budget` units; returns 1 if it made progress */
int zloc_fit_step(hint_zloc_t *h, zloc_relay_t *r, struct sp *t, long budget)
{
    zloc_fit_t *F = &r->fit;
    long start = budget;
    while (budget > 0 && r->kind == ZLOC_FIT) {
        int rc;
        switch (F->phase) {
        case ZLOC_PROBE:                                    /* two descents and two leaf reads */
            lens_probe(t, &F->lens);
            budget -= 256;
            F->phase = ZLOC_WALK;
            break;
        case ZLOC_WALK: {
            size_t had = F->build.count;
            rc = fit_walk(F, t, &budget);
            if (rc < 0 || (rc > 0 && !F->build.count)) { zloc_relay_drop(r); return 1; }
            if (!rc) return F->build.count != had;
            if (F->whole) {
                F->phase = ZLOC_KMIN;
                F->at = 0;
            } else {
                F->phase = ZLOC_BUILD;
                if (setup_bucket(F)) { zloc_relay_drop(r); return 1; }
            }
            break;
        }
        case ZLOC_KMIN:
            rc = fit_kmin(F, t, &budget);
            if (rc < 0) { zloc_relay_drop(r); return 1; }
            if (rc) { F->phase = ZLOC_KMAX; F->at = F->build.count; }
            break;
        case ZLOC_KMAX:
            if (fit_kmax(F, t, &budget)) {
                F->phase = ZLOC_BUILD;
                if (setup_whole(F)) { zloc_relay_drop(r); return 1; }
            }
            break;
        case ZLOC_BUILD:
            rc = build_step(&F->build, &budget);
            if (rc < 0) { zloc_relay_drop(r); return 1; }
            if (rc) fit_publish(h, r);
            break;
        }
    }
    return budget < start;
}

int hint_zloc_build(hint_zloc_t *h, struct sp *t)
{
    zloc_tab_t *before = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    hint_zloc_relay_abandon(h);
    zloc_fit_whole(h);
    for (int idle = 0; h->relay.kind == ZLOC_FIT && idle < 1000; )
        idle = zloc_fit_step(h, &h->relay, t, __LONG_MAX__ / 2) ? 0 : idle + 1;    /* a node being written: try again */
    if (h->relay.kind) hint_zloc_relay_abandon(h);
    if (__atomic_load_n(&h->cur, __ATOMIC_ACQUIRE) == before) return -1;
    __atomic_fetch_add(&h->rebuilds, 1, __ATOMIC_RELAXED);
    SP_WR(h->want_whole, 0);
    return 0;
}

/* the work a fit done at once may take: SP_ZLOC_DEEPEN_CAP leaves, walked at ~4 units each and built at up to ~4 buckets of ~3, with room to spare */
#define SP_ZLOC_FIT_NOW (ZLOC_ON(RELAY) ? 32L * SP_ZLOC_DEEPEN_CAP : __LONG_MAX__ / 2)

/*
 * Fit the bucket bk (a crowded leaf pair: deepen; a sub-table outgrown: refit). Done at once, as far as
 * SP_ZLOC_FIT_NOW units take it; a fit that needs more (or `big`, known to) goes on as the relay, if none
 * is running. Holding h->building.
 */
void zloc_fit_bucket(hint_zloc_t *h, struct sp *t, zloc_bucket_t bk, int big)
{
    if (bk.depth >= SP_ZLOC_MAXDEPTH || !ZLOC_ON(SUBTABLES)) return;
    if (!ZLOC_ON(RELAY)) big = 0;
    if (big) {
        if (h->relay.kind == ZLOC_IDLE) {
            fit_init(h, &h->relay, &bk);
            SP_WR(h->duty, 1);
        }
        return;
    }
    zloc_relay_t L;
    fit_init(h, &L, &bk);
    zloc_fit_step(h, &L, t, SP_ZLOC_FIT_NOW);
    if (L.kind == ZLOC_IDLE) return;                        /* published, or nothing to fit */
    /* only a fit that is big goes on as the relay; one that stopped at a node being written (a hot end of the
       tree) is dropped: handing it on keeps every thread's sampled operations at the relay's lock */
    if (h->relay.kind != ZLOC_IDLE || (ZLOC_ON(RELAY) && L.fit.build.count < SP_ZLOC_DEEPEN_CAP / 2)) { zloc_relay_drop(&L); return; }
    h->relay = L;                                           /* the rest by relay */
    h->relay.fit.build.lens = &h->relay.fit.lens;           /* (it pointed into L) */
    SP_WR(h->duty, 1);
}
