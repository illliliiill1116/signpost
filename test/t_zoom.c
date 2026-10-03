/*
 * L10 step 1: the zoom hierarchy (built on request, not yet maintained).
 * Drives the model directly, whatever SP_HINT is.
 *
 *   entry   sub-table pointers round-trip and never look like a leaf pair
 *   tables  on every distribution of the evaluation: every present key gets a valid
 *           candidate (lo <= key, reaches the key by walking right), nearly all
 *           within one step, at a modest memory cost and depth
 *   edges   empty and tiny trees, keys outside the top table, keys between leaves
 */
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "hint/models/zoom/zoom.h"
#include "hint/models/dmap/dmap.h"
#include "test.h"
#include "../eval/workload.h"

static void test_entry(void)
{
    rng_t r = {2024};
    for (int i = 0; i < 1000; i++) {
        void *p = aligned_alloc(64, 64);
        uint64_t e;
        CHECK(hent_make_sub(p, &e) == 1 && hent_is_sub(e) && hent_sub_ptr(e) == p, "sub pointer round trip");
        free(p);
        uint32_t leaf = (uint32_t)(rng_next(&r) & (((uint64_t)1 << HENT_IDX_BITS) - 1));
        uint32_t next = (uint32_t)(rng_next(&r) & (((uint64_t)1 << HENT_IDX_BITS) - 1));
        uint64_t s = rng_next(&r) >> 4, nf = s + 1 + rng_next(&r) % 1000;
        CHECK(!hent_is_sub(hent_make(s, 12, leaf, next, nf)), "a leaf pair looks like a sub-table");
    }
    uint64_t e;
    char buf[128];
    char *unaligned = buf + 1;
    CHECK(hent_make_sub(unaligned, &e) == 0, "an unaligned table must be refused");
}

typedef struct {
    size_t near_, hit, none, total;
    double bpl;
    uint64_t tables, depth;
} res_t;

/* all present keys of a tree made from `dist`, looked up through a zoom hierarchy built over it */
static res_t measure(dist_t dist, size_t n, int use_dmap)
{
    rng_t r = {777 + (uint64_t)dist};
    uint64_t *keys = pool_make(dist, n, &r);
    uint32_t *perm = perm_make(n, &r);
    sp_t *t = sp_new(NULL, NULL);
    for (size_t i = 0; i < n; i++) sp_put_u64(t, keys[perm[i]], 1);
    free(perm);

    hint_zoom_t z;
    hint_dmap_t d;
    hint_zoom_init(&z, t);
    hint_dmap_init(&d, t);
    CHECK((use_dmap ? hint_dmap_build(&d, t) : hint_zoom_build(&z, t)) == 0, "%s: build", dist_name(dist));

    res_t res = {0};
    res.total = n;
    for (size_t i = 0; i < n; i++) {
        uint64_t key = keys[i];
        node_t *c = use_dmap ? hint_dmap_land(&d, KK(key)) : hint_zoom_land(&z, KK(key));
        if (!c) { res.none++; continue; }
        CHECK(c->level == 0 && c->owner == t->id && KU(c->lo) <= key, "%s: candidate is not a leaf at or below the key", dist_name(dist));
        unsigned hops = 0;
        while (KU(c->hi) <= key) { c = c->next; hops++; }
        CHECK(KU(c->lo) <= key && key < KU(c->hi));
        if (hops == 0) res.hit++;
        if (hops <= 1) res.near_++;
    }
    sp_stats_t st;
    sp_check(t, &st, (char[200]){0}, 200);
    res.bpl = use_dmap ? (d.cur ? (double)(sizeof *d.cur + d.cur->nb * 8) / (double)st.nodes[0] : 0) : (double)z.bytes / (double)st.nodes[0];
    res.tables = z.tables;
    res.depth = z.max_depth;
    hint_zoom_free(&z);
    hint_dmap_free(&d);
    sp_free(t);
    free(keys);
    return res;
}

#if SP_HINT == SP_HINT_ZOOM
/* ---- maintained hierarchy: the tree's own events and feedback keep it useful ---- */

static uint64_t rnd(uint64_t *s) { rng_t r = {*s}; uint64_t v = rng_next(&r); *s = r.s; return v; }

/* clustered keys: 6 clumps, 200000 wide, far apart (the shape dmap cannot follow) */
static uint64_t clustered(uint64_t *s) { return (uint64_t)(1000 + (rnd(s) % 6) * 7000000 + rnd(s) % 200000); }

static void probe(const char *what, sp_t *t, const uint64_t *keys, size_t n, double min_valid, double min_close, double min_exact)
{
    size_t valid = 0, close = 0, exact = 0;
    for (size_t i = 0; i < n; i++) {
        node_t *c = hint_zoom_land(&t->hint, KK(keys[i]));
        if (!c || c->level != 0 || c->owner != t->id || KU(c->lo) > keys[i]) continue;
        valid++;
        unsigned hops = 0;
        while (KU(c->hi) <= keys[i]) { c = c->next; hops++; }
        if (hops <= 1) close++;
        if (hops == 0) exact++;
    }
    printf("  %-30s valid=%.1f%% exact=%.1f%% within-1-hop=%.1f%%  rebuilds=%llu repairs=%llu leaves=%llu\n", what,
           100.0 * valid / n, 100.0 * exact / n, 100.0 * close / n, (unsigned long long)t->hint.rebuilds,
           (unsigned long long)t->hint.repairs, (unsigned long long)t->hint.leaves);
    CHECK(valid >= n * min_valid, "%s: only %.1f%% of keys get a valid candidate", what, 100.0 * valid / n);
    CHECK(close >= n * min_close, "%s: only %.1f%% within one hop", what, 100.0 * close / n);
    CHECK(exact >= n * min_exact, "%s: only %.1f%% exact", what, 100.0 * exact / n);
}

/* events alone: repairs and rebuilds are off, so whatever quality remains comes from on_split / on_unlink */
static void test_events_alone(void)
{
    uint64_t s = 555;
    enum { N = 20000 };
    uint64_t *keys = malloc(2 * N * sizeof *keys);
    sp_t *t = sp_new(NULL, NULL);
    for (size_t i = 0; i < N; i++) { keys[i] = clustered(&s); sp_put_u64(t, keys[i], 1); }
    CHECK(hint_zoom_build(&t->hint, t) == 0);
    t->hint.frozen = 1;
    uint64_t rb = t->hint.rebuilds, rp = t->hint.repairs;
    probe("fresh hierarchy", t, keys, N, 0.99, 0.95, 0.80);

    for (size_t i = N; i < 2 * N; i++) { keys[i] = clustered(&s); sp_put_u64(t, keys[i], 1); }
    CHECK(t->hint.rebuilds == rb && t->hint.repairs == rp, "frozen, yet the hierarchy changed by itself");
    probe("after 2x growth, events only", t, keys, 2 * N, 0.97, 0.85, 0.50);

    size_t kept = 0;
    for (size_t i = 0; i < 2 * N; i++) { if (rnd(&s) % 10) sp_del_u64(t, keys[i]); else keys[kept++] = keys[i]; }
    probe("after deleting 90%, events only", t, keys, kept, 0.95, 0.75, 0.30);
    /* a hole: the middle of two clumps goes, whole leaves empty out and are unlinked; then it is refilled.
       Entries that named the dead leaves must point at the leaf that absorbed them. */
    uint64_t *all = malloc(2 * N * sizeof *all);
    for (size_t i = 0; i < 2 * N; i++) { all[i] = clustered(&s); sp_put_u64(t, all[i], 1); }
    size_t unlinked0 = t->unlinked;
    for (size_t i = 0; i < kept; i++)
        if ((keys[i] - 1000) % 7000000 >= 40000 && (keys[i] - 1000) % 7000000 < 160000) sp_del_u64(t, keys[i]);
    for (size_t i = 0; i < 2 * N; i++)
        if ((all[i] - 1000) % 7000000 >= 40000 && (all[i] - 1000) % 7000000 < 160000) sp_del_u64(t, all[i]);
    CHECK(t->unlinked > unlinked0 + 20, "the holes unlinked only %zu leaves", t->unlinked - unlinked0);
    size_t nf = 0;
    uint64_t *fresh = malloc(5000 * sizeof *fresh);
    while (nf < 5000) {
        uint64_t k = clustered(&s);
        if ((k - 1000) % 7000000 >= 40000 && (k - 1000) % 7000000 < 160000) { fresh[nf++] = k; sp_put_u64(t, k, 1); }
    }
    probe("refilled holes, events only", t, fresh, nf, 0.99, 0.90, 0.60);
    free(all);
    free(fresh);
    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    free(keys);
}

static void test_maintained(void)
{
    uint64_t s = 31337;
    enum { N = 40000 };
    uint64_t *keys = malloc(2 * N * sizeof *keys);
    sp_t *t = sp_new(NULL, NULL);
    CHECK(t->hint.cur == NULL);

    for (size_t i = 0; i < N; i++) { keys[i] = clustered(&s); sp_put_u64(t, keys[i], 1); }
    CHECK(t->hint.cur != NULL && t->hint.rebuilds >= 1, "no hierarchy after %d inserts (leaves=%llu)", N, (unsigned long long)t->hint.leaves);
    for (size_t i = 0; i < N; i++) sp_get_u64(t, keys[i], NULL);            /* let feedback repair what splits left behind */
    probe("after first fill", t, keys, N, 0.97, 0.90, 0.60);

    uint64_t rb = t->hint.rebuilds;
    for (size_t i = N; i < 2 * N; i++) { keys[i] = clustered(&s); sp_put_u64(t, keys[i], 1); }
    probe("while growing (no reads)", t, keys, 2 * N, 0.95, 0.80, 0.40);
    for (size_t i = 0; i < 2 * N; i++) sp_get_u64(t, keys[i], NULL);
    probe("after reads", t, keys, 2 * N, 0.97, 0.90, 0.60);
    CHECK(t->hint.rebuilds >= rb);

    size_t kept = 0;
    for (size_t i = 0; i < 2 * N; i++) { if (rnd(&s) % 10) sp_del_u64(t, keys[i]); else keys[kept++] = keys[i]; }
    probe("after deleting 90%", t, keys, kept, 0.90, 0.70, 0.20);
    for (size_t i = 0; i < kept; i++) sp_get_u64(t, keys[i], NULL);
    probe("after reads", t, keys, kept, 0.95, 0.85, 0.40);
    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);

    /* an ever-growing tail: new leaves appear above the top table, which must trigger rebuilds */
    t = sp_new(NULL, NULL);
    for (size_t i = 0; i < 2 * N; i++) { keys[i] = (uint64_t)(1000 + 10 * i); sp_put_u64(t, keys[i], 1); }
    CHECK(t->hint.rebuilds >= 2, "appending never rebuilt the hierarchy more than once (%llu)", (unsigned long long)t->hint.rebuilds);
    probe("ascending append (recent)", t, keys + N, N, 0.90, 0.85, 0.50);
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    free(keys);
}

/* a clump that appears after the build, inside one coarse bucket: feedback grows a table for it */
static void test_deepen(void)
{
    uint64_t s = 99;
    enum { N = 30000, M = 8000 };
    sp_t *t = sp_new(NULL, NULL);
    for (size_t i = 0; i < N; i++) sp_put_u64(t, (uint64_t)(1000 + rnd(&s) % 50000000), 1);
    CHECK(hint_zoom_build(&t->hint, t) == 0);
    t->hint.frozen = 1;                                     /* the clump is inserted without feedback, then only feedback is at work */
    uint64_t *fresh = malloc(M * sizeof *fresh);
    uint64_t base = 20000000;
    for (size_t i = 0; i < M; i++) { fresh[i] = base + (uint64_t)(rnd(&s) % 30000); sp_put_u64(t, fresh[i], 1); }
    probe("new clump, before reads", t, fresh, M, 0.95, 0.0, 0.0);
    t->hint.frozen = 0;
    t->hint.building = 1;                                   /* nobody may rebuild */
    for (int round = 0; round < 3; round++)
        for (size_t i = 0; i < M; i++) sp_get_u64(t, fresh[i], NULL);
    CHECK(t->hint.deepened > 0, "feedback never grew a sub-table");
    probe("new clump, after reads", t, fresh, M, 0.95, 0.90, 0.60);
    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    free(fresh);
}
#endif

int main(void)
{
    printf("SP_CAP=%zu T=%d BPL=%d MAXDEPTH=%d\n", (size_t)SP_CAP, SP_ZOOM_T, SP_ZOOM_BPL, SP_ZOOM_MAXDEPTH);
    test_entry();

    static const dist_t dists[] = {D_UNIFORM, D_DENSE, D_STRIDE, D_CLUSTER, D_LOGUNI, D_PARETO, D_FRACTAL, D_TWOBLOCK, D_TIMESTAMP};
    for (size_t i = 0; i < sizeof dists / sizeof *dists; i++) {
        res_t zr = measure(dists[i], 60000, 0), dr = measure(dists[i], 60000, 1);
        printf("  %-10s zoom: hit %5.1f%% near %5.1f%%  %5.1f B/leaf  %llu tables, %llu deep    (dmap: hit %5.1f%% near %5.1f%%)\n",
               dist_name(dists[i]), 100.0 * zr.hit / zr.total, 100.0 * zr.near_ / zr.total, zr.bpl, (unsigned long long)zr.tables,
               (unsigned long long)zr.depth, 100.0 * dr.hit / dr.total, 100.0 * dr.near_ / dr.total);
        CHECK(zr.none == 0, "%s: %zu present keys got no candidate", dist_name(dists[i]), zr.none);
        CHECK(zr.near_ >= zr.total * 95 / 100, "%s: only %.1f%% within one step", dist_name(dists[i]), 100.0 * zr.near_ / zr.total);
        CHECK(zr.hit >= zr.total * 70 / 100, "%s: only %.1f%% exact", dist_name(dists[i]), 100.0 * zr.hit / zr.total);
        CHECK(zr.bpl <= 120.0, "%s: %.1f bytes per leaf", dist_name(dists[i]), zr.bpl);
        CHECK(zr.depth <= SP_ZOOM_MAXDEPTH);
    }

    /* edges */
    sp_t *t = sp_new(NULL, NULL);
    hint_zoom_t z;
    hint_zoom_init(&z, t);
    CHECK(hint_zoom_build(&z, t) == -1 && z.cur == NULL, "an empty tree has nothing to index");
    CHECK(hint_zoom_land(&z, KK(5)) == NULL);
    sp_put_u64(t, 1000, 1);
    CHECK(hint_zoom_build(&z, t) == 0, "one key");
    CHECK(hint_zoom_land(&z, KK(1000)) == t->head[0], "a single leaf is every candidate");
    CHECK(hint_zoom_land(&z, KK(999)) == NULL, "below the top table");
    for (uint64_t k = 2000; k < 2000 + 40000; k += 7) sp_put_u64(t, k, 1);
    CHECK(hint_zoom_build(&z, t) == 0);
    node_t *c = hint_zoom_land(&z, KK(1000));
    CHECK(c && KU(c->lo) <= 1000, "first key");
    CHECK(hint_zoom_land(&z, KK(UINT64_MAX - 1)) == NULL, "far above the top table");
    for (uint64_t k = 2001; k < 2000 + 40000; k += 7) {     /* keys that are not stored */
        c = hint_zoom_land(&z, KK(k));
        CHECK(c && KU(c->lo) <= k, "absent key %llu", (unsigned long long)k);
    }
    hint_zoom_free(&z);
    sp_free(t);

#if SP_HINT == SP_HINT_ZOOM
    test_events_alone();
    test_maintained();
    test_deepen();
#endif
    ebr_quiesce();
    mem_stats_t ms;
    mem_stats(&ms);
    CHECK(ms.live == 0, "%zu nodes not returned", ms.live);
    return TEST_DONE();
}
