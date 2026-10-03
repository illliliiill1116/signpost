/*
 * L9 step 1: the direct-mapped table (built on request, not yet maintained).
 * Drives the dmap model directly, whatever SP_HINT is.
 *
 *   entry     dmap_make / dmap_pick: the pick never names a leaf above the key
 *   snapshot  sp_leaf_snapshot lists exactly the leaves, in order, with the key range
 *   table     after a build on a quiet tree every in-range key gets a candidate
 *             with lo <= key (the valid-start lemma), and most are a hit or one hop
 *   edges     empty tree, keys outside the table
 */
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "hint/models/dmap/dmap.h"
#include "test.h"

static uint64_t rnd(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

/* ---- entry ---- */

static void test_entry(void)
{
    uint64_t s = 77;
    /* pack / unpack */
    for (int i = 0; i < 1000; i++) {
        uint32_t leaf = (uint32_t)(rnd(&s) & (((uint64_t)1 << DMAP_IDX_BITS) - 1));
        uint32_t next = (uint32_t)(rnd(&s) & (((uint64_t)1 << DMAP_IDX_BITS) - 1));
        uint64_t q = rnd(&s) % DMAP_Q_SUB;
        uint64_t e = (uint64_t)leaf | (uint64_t)next << DMAP_IDX_BITS | q << (2 * DMAP_IDX_BITS);
        CHECK(dmap_e_leaf(e) == leaf && dmap_e_next(e) == next && dmap_e_q(e) == q);
    }

    /* the pick never names `next` for a key below next's start, for every width */
    for (unsigned shift = 0; shift <= 40; shift += (shift < 16 ? 1 : 6)) {
        for (int trial = 0; trial < 200; trial++) {
            uint64_t base = rnd(&s) % ((uint64_t)1 << 50), width = (uint64_t)1 << shift;
            uint64_t nf = base + 1 + rnd(&s) % (width > 1 ? width - 1 : 1);     /* inside the bucket, > s */
            if (shift == 0) nf = base;                                         /* degenerate: no room for a next */
            uint64_t e = dmap_make(base, shift, 11, 22, nf);
            CHECK(dmap_e_leaf(e) == 11);
            if (shift == 0) { CHECK(dmap_e_next(e) == 0 && dmap_e_q(e) == 0, "shift 0 has no next"); continue; }
            CHECK(dmap_e_q(e) < DMAP_Q_SUB);
            uint64_t step = width / 512 ? width / 512 : 1;
            for (uint64_t off = 0; off < width; off += step) {
                uint32_t p = dmap_pick(base, shift, e, base + off);
                CHECK(p == 11 || p == 22);
                if (p == 22) CHECK(base + off >= nf, "shift %u: key offset %llu sent to next that starts at offset %llu", shift,
                                   (unsigned long long)off, (unsigned long long)(nf - base));
            }
            /* the last key of the bucket is always sent to next when next is recorded at all */
            if (dmap_e_next(e)) CHECK(dmap_pick(base, shift, e, base + width - 1) == 22);
        }
    }
    /* a next outside the bucket is dropped */
    CHECK(dmap_e_next(dmap_make(100, 4, 1, 2, 100 + 16)) == 0 && dmap_e_next(dmap_make(100, 4, 1, 2, 99)) == 0);
}

/* ---- tree helpers ---- */

typedef uint64_t (*gen_fn)(uint64_t *s, size_t i);
static uint64_t g_uniform(uint64_t *s, size_t i) { (void)i; return (uint64_t)(1000 + rnd(s) % 4000000); }
static uint64_t g_seq(uint64_t *s, size_t i)     { (void)s; return (uint64_t)(1000 + 7 * i); }
static uint64_t g_cluster(uint64_t *s, size_t i) { return (uint64_t)(1000 + (i % 5) * 1000000 + rnd(s) % 3000); }

static sp_t *make_tree(gen_fn gen, size_t n, uint64_t *kmin, uint64_t *kmax)
{
    uint64_t s = 4242;
    sp_t *t = sp_new(NULL, NULL);
    *kmin = UINT64_MAX; *kmax = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t k = gen(&s, i);
        sp_put_u64(t, k, k * 3);
        if (k < *kmin) *kmin = k;
        if (k > *kmax) *kmax = k;
    }
    return t;
}

static void test_snapshot(void)
{
    uint64_t kmin, kmax;
    sp_t *t = make_tree(g_uniform, 30000, &kmin, &kmax);
    sp_stats_t st;
    char err[200];
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "%s", err);

    hint_fence_t *f = malloc((st.nodes[0] + 10) * sizeof *f);
    hint_snap_t snap;
    sp_leaf_snapshot(t, f, st.nodes[0] + 10, &snap);
    CHECK(snap.n == st.nodes[0], "snapshot lists %zu leaves, tree has %zu", snap.n, st.nodes[0]);
    CHECK(snap.has_keys && KU(snap.kmin) == kmin && KU(snap.kmax) == kmax, "key range %llu..%llu, expected %llu..%llu",
          (unsigned long long)KU(snap.kmin), (unsigned long long)KU(snap.kmax), (unsigned long long)kmin, (unsigned long long)kmax);
    CHECK(KU(f[0].lo) == ((uint64_t)0));
    size_t i = 0;
    for (node_t *n = t->head[0]; n && i < snap.n; n = n->next, i++)
        CHECK(f[i].leaf == n && KU(f[i].lo) == KU(n->lo), "leaf %zu differs", i);
    for (size_t j = 1; j < snap.n; j++) CHECK(KU(f[j - 1].lo) < KU(f[j].lo));

    /* a cap smaller than the list: truncated, still in order */
    hint_fence_t small[5];
    sp_leaf_snapshot(t, small, 5, &snap);
    CHECK(snap.n == 5 && small[0].leaf == t->head[0]);
    free(f);
    sp_free(t);
}

/* ---- table on a quiet tree ---- */

static void measure(const char *name, gen_fn gen, size_t n)
{
    uint64_t kmin, kmax;
    sp_t *t = make_tree(gen, n, &kmin, &kmax);
    hint_dmap_t h;
    hint_dmap_init(&h, t);
    CHECK(hint_dmap_build(&h, t) == 0, "build");
    CHECK(h.cur != NULL);

    uint64_t s = 99;
    size_t probes = 200000, hit = 0, one = 0, far = 0, none = 0;
    for (size_t i = 0; i < probes; i++) {
        uint64_t key = kmin + (uint64_t)(rnd(&s) % (kmax - kmin + 1));
        node_t *c = hint_dmap_land(&h, KK(key));
        if (!c) { none++; continue; }
        CHECK(c->level == 0 && c->owner == t->id, "candidate is not a leaf of this tree");
        CHECK(KU(c->lo) <= key, "%s: candidate above the key: lo=%llu key=%llu", name, (unsigned long long)KU(c->lo), (unsigned long long)key);
        unsigned hops = 0;
        while (KU(c->hi) <= key) { c = c->next; hops++; }        /* no cap: a crowded bucket is many hops (what sub-tables are for) */
        CHECK(c && KU(c->lo) <= key && key < KU(c->hi), "%s: walking right from the candidate does not reach the key", name);
        if (hops == 0) hit++; else if (hops == 1) one++; else far++;
    }
    sp_stats_t st;
    sp_check(t, &st, (char[200]){0}, 200);
    printf("  %-8s leaves=%zu nb=%llu shift=%u  hit=%.1f%% +1hop=%.1f%% farther=%.1f%% none=%.1f%%\n", name, st.nodes[0],
           (unsigned long long)h.cur->nb, h.cur->shift, 100.0 * hit / probes, 100.0 * one / probes, 100.0 * far / probes,
           100.0 * none / probes);
    CHECK(none == 0, "%s: keys inside the key range got no candidate", name);

    if (gen == g_uniform || gen == g_seq) {
        CHECK(hit + one >= probes * 9 / 10, "%s: only %.1f%% within one hop", name, 100.0 * (hit + one) / probes);
    }

    /* outside the table: nothing */
    CHECK(hint_dmap_land(&h, KK(((uint64_t)0) + 1)) == NULL || kmin <= 1, "below the range");
    CHECK(hint_dmap_land(&h, KK(UINT64_MAX - 1)) == NULL, "far above the range");

    hint_dmap_free(&h);
    sp_free(t);
}

static void test_edges(void)
{
    sp_t *t = sp_new(NULL, NULL);
    hint_dmap_t h;
    hint_dmap_init(&h, t);
    CHECK(hint_dmap_build(&h, t) == -1 && h.cur == NULL, "an empty tree has nothing to index");
    CHECK(hint_dmap_land(&h, KK(5)) == NULL);
    sp_put_u64(t, 50, 1);
    CHECK(hint_dmap_build(&h, t) == 0, "one key");
    node_t *c = hint_dmap_land(&h, KK(50));
    CHECK(c == t->head[0], "a single leaf is every candidate");
    for (uint64_t k = 51; k < 60; k++) (void)hint_dmap_land(&h, KK(k));
    hint_dmap_free(&h);
    sp_free(t);
}

#if SP_HINT == SP_HINT_DMAP
/* ---- maintained table: nobody calls hint_dmap_build, the tree's own events and feedback do ---- */

static void probe_exact(const char *what, sp_t *t, const uint64_t *keys, size_t n, double min_valid, double min_close, double min_exact)
{
    size_t valid = 0, close = 0, exact = 0;
    for (size_t i = 0; i < n; i++) {
        node_t *c = hint_dmap_land(&t->hint, KK(keys[i]));
        if (!c || c->level != 0 || c->owner != t->id || KU(c->lo) > keys[i]) continue;
        valid++;
        unsigned hops = 0;
        while (KU(c->hi) <= keys[i]) { c = c->next; hops++; }
        if (hops <= 1) close++;
        if (hops == 0) exact++;
    }
    printf("  %-26s valid=%.1f%% exact=%.1f%% within-1-hop=%.1f%%  rebuilds=%llu repairs=%llu leaves=%llu\n", what,
           100.0 * valid / n, 100.0 * exact / n, 100.0 * close / n, (unsigned long long)t->hint.rebuilds,
           (unsigned long long)t->hint.repairs, (unsigned long long)t->hint.leaves);
    CHECK(valid >= n * min_valid, "%s: only %.1f%% of keys get a valid candidate", what, 100.0 * valid / n);
    CHECK(close >= n * min_close, "%s: only %.1f%% within one hop", what, 100.0 * close / n);
    CHECK(exact >= n * min_exact, "%s: only %.1f%% exact", what, 100.0 * exact / n);
}

/* how good the table is for the given keys, by probing it directly (nothing runs concurrently) */
static void probe(const char *what, sp_t *t, const uint64_t *keys, size_t n, double min_valid, double min_close)
{
    probe_exact(what, t, keys, n, min_valid, min_close, 0.0);
}

/* events alone: repairs and rebuilds are off, so whatever quality remains comes from on_split / on_unlink */
static void test_events_alone(void)
{
    uint64_t s = 555;
    enum { N = 20000 };
    uint64_t *keys = malloc(2 * N * sizeof *keys);
    sp_t *t = sp_new(NULL, NULL);
    for (size_t i = 0; i < N; i++) { keys[i] = (uint64_t)(1000 + rnd(&s) % 50000000); sp_put_u64(t, keys[i], 1); }
    CHECK(hint_dmap_build(&t->hint, t) == 0);
    t->hint.frozen = 1;
    uint64_t rb = t->hint.rebuilds, rp = t->hint.repairs;
    probe_exact("fresh table", t, keys, N, 0.99, 0.99, 0.95);

    for (size_t i = N; i < 2 * N; i++) { keys[i] = (uint64_t)(1000 + rnd(&s) % 50000000); sp_put_u64(t, keys[i], 1); }
    CHECK(t->hint.rebuilds == rb && t->hint.repairs == rp, "frozen, yet the table changed by itself");
    probe_exact("after 2x growth, events only", t, keys, 2 * N, 0.99, 0.97, 0.85);

    size_t kept = 0;
    for (size_t i = 0; i < 2 * N; i++) { if (rnd(&s) % 10) sp_del_u64(t, keys[i]); else keys[kept++] = keys[i]; }
    probe_exact("after deleting 90%, events only", t, keys, kept, 0.97, 0.90, 0.60);
    /* a hole: every key in the middle of the key space goes, whole leaves empty out and are unlinked; then the
       hole is refilled. Entries that named the dead leaves must point at the leaf that absorbed them. */
    uint64_t lo_cut = 1000 + 50000000 / 4, hi_cut = 1000 + 3 * (50000000 / 4);
    uint64_t *fresh = malloc(5000 * sizeof *fresh);
    for (size_t i = 0; i < 2 * N; i++) sp_put_u64(t, keys[i], 1);             /* back to the full set (duplicates are updates) */
    size_t unlinked0 = t->unlinked, holes = 0;
    for (size_t i = 0; i < 2 * N; i++)
        if (keys[i] >= lo_cut && keys[i] < hi_cut && sp_del_u64(t, keys[i]) == 1) holes++;
    CHECK(t->unlinked > unlinked0 + 20, "the hole unlinked only %zu leaves (%zu keys)", t->unlinked - unlinked0, holes);
    for (size_t i = 0; i < 5000; i++) {
        fresh[i] = lo_cut + (uint64_t)(rnd(&s) % (hi_cut - lo_cut));
        sp_put_u64(t, fresh[i], 1);
    }
    probe_exact("refilled hole, events only", t, fresh, 5000, 0.99, 0.95, 0.80);
    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    free(keys);
    free(fresh);
}

static void test_maintained(void)
{
    uint64_t s = 31337;
    enum { N = 40000 };
    uint64_t *keys = malloc(2 * N * sizeof *keys);
    sp_t *t = sp_new(NULL, NULL);
    CHECK(t->hint.cur == NULL);

    for (size_t i = 0; i < N; i++) { keys[i] = (uint64_t)(1000 + rnd(&s) % 50000000); sp_put_u64(t, keys[i], 1); }
    CHECK(t->hint.cur != NULL && t->hint.rebuilds >= 1, "no table after %d inserts (leaves=%llu)", N, (unsigned long long)t->hint.leaves);
    for (size_t i = 0; i < N; i++) sp_get_u64(t, keys[i], NULL);            /* let feedback repair what splits left behind */
    probe("after first fill", t, keys, N, 0.95, 0.90);

    uint64_t rb = t->hint.rebuilds;
    for (size_t i = N; i < 2 * N; i++) { keys[i] = (uint64_t)(1000 + rnd(&s) % 50000000); sp_put_u64(t, keys[i], 1); }
    CHECK(t->hint.rebuilds > rb, "the tree doubled but the table was never rebuilt");
    probe("while growing (no reads)", t, keys, 2 * N, 0.90, 0.80);
    for (size_t i = 0; i < 2 * N; i++) sp_get_u64(t, keys[i], NULL);
    probe("after reads", t, keys, 2 * N, 0.95, 0.90);

    /* delete most keys: leaves are unlinked, entries naming them must be fixed or repaired */
    size_t kept = 0;
    for (size_t i = 0; i < 2 * N; i++) {
        if (rnd(&s) % 10) sp_del_u64(t, keys[i]); else keys[kept++] = keys[i];
    }
    probe("after deleting 90%", t, keys, kept, 0.90, 0.70);
    for (size_t i = 0; i < kept; i++) sp_get_u64(t, keys[i], NULL);
    probe("after reads", t, keys, kept, 0.95, 0.85);
    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);

    /* an ever-growing tail: new leaves appear above the covered range, which must trigger rebuilds */
    t = sp_new(NULL, NULL);
    for (size_t i = 0; i < 2 * N; i++) { keys[i] = (uint64_t)(1000 + 10 * i); sp_put_u64(t, keys[i], 1); }
    CHECK(t->hint.rebuilds >= 2, "appending never rebuilt the table more than once (%llu)", (unsigned long long)t->hint.rebuilds);
    probe("ascending append (recent)", t, keys + N, N, 0.90, 0.85);
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    free(keys);
}
#endif

int main(void)
{
    printf("SP_CAP=%zu DMAP_IDX_BITS=%d DMAP_Q_BITS=%d BPL=%d\n", (size_t)SP_CAP,
           DMAP_IDX_BITS, DMAP_Q_BITS, SP_DMAP_BPL);
    test_entry();
    test_snapshot();
    test_edges();
    measure("uniform", g_uniform, 60000);
    measure("seq",     g_seq,     60000);
    measure("cluster", g_cluster, 60000);
#if SP_HINT == SP_HINT_DMAP
    test_events_alone();
    test_maintained();
#endif
    ebr_quiesce();
    mem_stats_t ms;
    mem_stats(&ms);
    CHECK(ms.live == 0, "%zu nodes not returned", ms.live);
    return TEST_DONE();
}
