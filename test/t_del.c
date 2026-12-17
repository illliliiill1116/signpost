/*
 * L6: delete, and the unlinking of emptied or sparse leaves and of the nodes above them (del.c).
 *
 *   single thread  insert N keys, delete them in three patterns against a
 *                  sorted-array model, checking the structure along the way.
 *                  Deleting everything must leave one node per level (the
 *                  heads): every other leaf is unlinked, and so is every
 *                  internal node that loses its last child.
 *   sparse         delete 95% of the keys at random: sparse leaves merge into
 *                  their left neighbours.
 *   window         a sliding window (insert i, delete i - W) of 8-byte and of
 *                  string keys, upwards and downwards: the tree must stay the
 *                  size of the window, with the right keys, as first children
 *                  and whole subtrees go.
 *   window threads the same with threads, each sliding its own keys, while
 *                  every thread reads keys that never change at both ends and
 *                  scans across the window.
 *   churn          threads insert and delete disjoint, interleaved key sets
 *                  while everybody reads a sparse set of "stable" keys that
 *                  never change. A key's owner is the only writer, so its state
 *                  is known exactly and every get/put/del result is checkable.
 *                  Phases alternate between delete-heavy and insert-heavy so
 *                  leaves empty out, get unlinked and refill.
 */
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "test.h"

static uint64_t rnd(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

static uint64_t key_of(size_t i) { return (uint64_t)(3 * i + 1); }

/* ---- single thread ---- */

#define N 20000

static void structure(sp_t *t, const uint8_t *present, size_t n, const char *what, int expect_minimal)
{
    char err[200];
    sp_stats_t st;
    if (sp_check(t, &st, err, sizeof err)) { CHECK(0, "%s: %s", what, err); return; }
    size_t live = 0;
    for (size_t i = 0; i < n; i++) live += present[i];
    CHECK(st.keys == live, "%s: tree has %zu keys, model %zu", what, st.keys, live);
    for (size_t i = 0; i < n; i++) {
        uint64_t v = ~0ull;
        int r = sp_get_u64(t, key_of(i), &v);
        CHECK(r == present[i], "%s: key %zu present=%d, tree says %d", what, i, present[i], r);
        if (r) CHECK(v == key_of(i) * 7, "%s: key %zu value %llu", what, i, (unsigned long long)v);
    }
    if (expect_minimal && st.height > 1) {
        for (unsigned l = 0; l < st.height; l++)
            CHECK(st.nodes[l] == 1, "%s: %zu nodes on level %u: empty nodes were not unlinked", what, st.nodes[l], l);
        CHECK(st.unlinked > 0 && st.unlinked_inner > 0, "%s: nothing was unlinked", what);
    }
    printf("  %-22s keys=%-6zu height=%u nodes/level:", what, st.keys, st.height);
    for (unsigned l = 0; l < st.height; l++) printf(" %zu", st.nodes[l]);
    printf("  unlinked=%zu\n", st.unlinked);
}

enum { P_ASC, P_DESC, P_RANDOM };

static void run(const char *name, int pattern)
{
    uint64_t s = 0x1234567 + (uint64_t)pattern;
    sp_t *t = sp_new(NULL, NULL);
    uint8_t *present = calloc(N, 1);
    size_t *order = malloc(N * sizeof *order);
    char what[64];

    for (size_t i = 0; i < N; i++) {
        CHECK(sp_put_u64(t, key_of(i), key_of(i) * 7) == 1);
        present[i] = 1;
        order[i] = pattern == P_DESC ? N - 1 - i : i;
    }
    if (pattern == P_RANDOM)
        for (size_t i = N; i > 1; i--) { size_t j = rnd(&s) % i; size_t x = order[i - 1]; order[i - 1] = order[j]; order[j] = x; }

    printf("%s:\n", name);
    structure(t, present, N, "full", 0);

    /* absent keys (0 and UINT64_MAX are keys like any other, docs/keys.md) */
    CHECK(sp_del_u64(t, ((uint64_t)0)) == 0 && sp_del_u64(t, UINT64_MAX) == 0, "the extreme keys are absent");
    CHECK(sp_del_u64(t, key_of(3) + 1) == 0, "deleting an absent key");

    for (size_t i = 0; i < N; i++) {
        size_t k = order[i];
        CHECK(sp_del_u64(t, key_of(k)) == 1, "%s: delete #%zu", name, i);
        present[k] = 0;
        CHECK(sp_del_u64(t, key_of(k)) == 0, "%s: second delete of #%zu", name, i);
        if (i == N / 2 || i % 2999 == 0) {
            char err[200];
            CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s: after %zu deletes: %s", name, i, err);
        }
        if (i == N / 2) {
            snprintf(what, sizeof what, "half deleted");
            structure(t, present, N, what, 0);
        }
    }
    structure(t, present, N, "all deleted", 1);

    /* the emptied tree must take inserts again, and reuse its ranges */
    for (size_t i = 0; i < N; i += 2) {
        CHECK(sp_put_u64(t, key_of(i), key_of(i) * 7) == 1, "reinsert %zu", i);
        present[i] = 1;
    }
    structure(t, present, N, "half reinserted", 0);
    sp_free(t);
    free(present); free(order);
}

/* ---- churn ---- */

#define THREADS    6
#define STABLE_MOD 256      /* key i is stable iff i % STABLE_MOD == STABLE_MOD - 1 */
#define PHASE      20000

typedef struct {
    sp_t    *t;
    size_t   n;
    uint8_t *pres;          /* pres[i]: churn key i is in the tree; written only by its owner */
    size_t   ops;           /* per thread */
    uint64_t seed;
} ctx_t;

static int stable(size_t i) { return i % STABLE_MOD == STABLE_MOD - 1; }

static void churn_worker(void *arg, int tid)
{
    ctx_t   *c = arg;
    uint64_t s = 0x9E3779B97F4A7C15ull * (uint64_t)(tid + 1) + c->seed;

    for (size_t op = 0; op < c->ops; op++) {
        /* delete-heavy and insert-heavy phases take turns */
        int del_heavy = (op / PHASE) % 2 == 0;

        size_t r = rnd(&s) % c->n;
        if (op % 4 == 3) {                                    /* read a stable key: always present */
            size_t i = r - r % STABLE_MOD + STABLE_MOD - 1;
            if (i >= c->n) continue;
            uint64_t v = 0;
            CHECK(sp_get_u64(c->t, key_of(i), &v) == 1 && v == key_of(i) * 7, "stable key %zu lost", i);
            continue;
        }
        size_t i = r - r % THREADS + (size_t)tid;             /* my keys: i % THREADS == tid */
        if (i >= c->n || stable(i)) continue;

        uint64_t v = 0;
        int want_del = (int)(rnd(&s) % 100) < (del_heavy ? 99 : 30);   /* delete phase leaves ~1% of the keys */
        if (want_del) {
            CHECK(sp_del_u64(c->t, key_of(i)) == c->pres[i], "del %zu (present=%d)", i, c->pres[i]);
            c->pres[i] = 0;
        } else {
            CHECK(sp_put_u64(c->t, key_of(i), key_of(i) * 7) == !c->pres[i], "put %zu (present=%d)", i, c->pres[i]);
            c->pres[i] = 1;
        }
        int g = sp_get_u64(c->t, key_of(i), &v);
        CHECK(g == c->pres[i], "get %zu: tree says %d, owner says %d", i, g, c->pres[i]);
        if (g) CHECK(v == key_of(i) * 7, "get %zu value %llu", i, (unsigned long long)v);
    }
}

static void churn(size_t n, uint64_t seed)
{
    ctx_t c = {.n = n, .pres = calloc(n, 1), .ops = 200000, .seed = seed};
    c.t = sp_new(NULL, NULL);
    for (size_t i = 0; i < n; i++) {
        CHECK(sp_put_u64(c.t, key_of(i), key_of(i) * 7) == 1);
        c.pres[i] = 1;
    }
    test_parallel(THREADS, churn_worker, &c);

    char err[200];
    sp_stats_t st;
    if (sp_check(c.t, &st, err, sizeof err)) { CHECK(0, "churn: %s", err); return; }
    size_t live = 0;
    for (size_t i = 0; i < n; i++) {
        live += c.pres[i];
        CHECK(sp_get_u64(c.t, key_of(i), NULL) == c.pres[i], "churn: final state of key %zu", i);
    }
    CHECK(st.keys == live, "churn: %zu keys in the tree, expected %zu", st.keys, live);
    printf("  churn n=%zu keys=%zu height=%u nodes/level:", n, st.keys, st.height);
    for (unsigned l = 0; l < st.height; l++) printf(" %zu", st.nodes[l]);
    printf("  unlinked=%zu\n", st.unlinked);
    sp_free(c.t);
    free(c.pres);
}

/* ---- sparse: 95% deleted at random ---- */

static void sparse(void)
{
    uint64_t s = 0x5eed;
    sp_t    *t = sp_new(NULL, NULL);
    size_t  *order = malloc(N * sizeof *order);
    for (size_t i = 0; i < N; i++) {
        sp_put_u64(t, key_of(i), key_of(i) * 7);
        order[i] = i;
    }
    for (size_t i = N; i > 1; i--) { size_t j = rnd(&s) % i; size_t x = order[i - 1]; order[i - 1] = order[j]; order[j] = x; }
    sp_stats_t st;
    char       err[200];
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "sparse: %s", err);
    size_t full_leaves = st.nodes[0], kept = N / 20;
    for (size_t i = kept; i < N; i++) CHECK(sp_del_u64(t, key_of(order[i])) == 1, "sparse: delete %zu", i);
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "sparse: %s", err);
    CHECK(st.keys == kept, "sparse: %zu keys, expected %zu", st.keys, kept);
    for (size_t i = 0; i < kept; i++) CHECK(sp_get_u64(t, key_of(order[i]), NULL) == 1, "sparse: key %zu lost", order[i]);
    /* a leaf with at most cap / 8 keys merges when it can: on average a leaf keeps more than cap / 16 */
    CHECK(st.nodes[0] * (SP_CAP / 16) < kept, "sparse: %zu leaves (of %zu) for %zu keys", st.nodes[0], full_leaves, kept);
    printf("  sparse: %zu keys in %zu leaves (%zu before the deletes), unlinked %zu leaves\n", st.keys, st.nodes[0], full_leaves, st.unlinked);
    sp_free(t);
    free(order);
}

/* ---- window: insert i, delete i - W ---- */

#define WINDOW 12000
#define SLIDE  300000

/* string keys: records are the keys of a table, the value names one */
static char (*skeys)[24];
static sp_key_ref skey_of(uint64_t v, void *ctx)
{
    (void)ctx;
    return (sp_key_ref){skeys[v], strlen(skeys[v])};
}

static int wput(sp_t *t, size_t i)   { return t->kf ? sp_put(t, skeys[i], strlen(skeys[i]), i, NULL) : sp_put_u64(t, key_of(i), i); }
static int wdel(sp_t *t, size_t i)   { return t->kf ? sp_del(t, skeys[i], strlen(skeys[i]), NULL) : sp_del_u64(t, key_of(i)); }
static int wget(sp_t *t, size_t i)
{
    uint64_t v = ~0ull;
    int      r = t->kf ? sp_get(t, skeys[i], strlen(skeys[i]), &v) : sp_get_u64(t, key_of(i), &v);
    CHECK(!r || v == i, "window: key %zu has value %llu", i, (unsigned long long)v);
    return r;
}

/* the tree holds about the window: its nodes, a few per level more than its keys need */
static size_t nodes_of(const sp_stats_t *st)
{
    size_t total = 0;
    for (unsigned l = 0; l < st->height; l++) total += st->nodes[l];
    return total;
}

static void window(int strings, int down)
{
    sp_t      *t = strings ? sp_new(skey_of, NULL) : sp_new(NULL, NULL);
    sp_stats_t st;
    char       err[200];
    size_t     max_nodes = 0, bound = 2 * WINDOW / (strings ? SP_CAP_REC / 2 : SP_CAP / 2) + 16;
    for (size_t j = 0; j < SLIDE; j++) {
        size_t i = down ? SLIDE - 1 - j : j;                 /* downwards: the window's low end grows, its high end goes */
        CHECK(wput(t, i) == 1, "window: put %zu", i);
        if (j >= WINDOW) {
            size_t gone = down ? i + WINDOW : i - WINDOW;
            CHECK(wdel(t, gone) == 1, "window: delete %zu", gone);
            CHECK(wget(t, gone) == 0, "window: %zu still there", gone);
        }
        if (j % 20011 == 20010) {
            CHECK(sp_check(t, &st, err, sizeof err) == 0, "window: %s", err);
            CHECK(st.keys == WINDOW, "window: %zu keys", st.keys);
            if (nodes_of(&st) > max_nodes) max_nodes = nodes_of(&st);
            for (size_t k = 0; k < WINDOW; k += 97) {
                size_t in = down ? i + k : i - k;
                CHECK(wget(t, in) == 1, "window: %zu lost", in);
            }
        }
    }
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "window: %s", err);
    CHECK(max_nodes <= bound, "window: %zu nodes for %d keys (bound %zu)", max_nodes, WINDOW, bound);
    CHECK(st.unlinked_inner > 0, "window: no internal node was unlinked");
    printf("  window %s %s: at most %zu nodes for %d keys, height %u, unlinked %zu leaves and %zu internal nodes\n",
           strings ? "strings" : "u64", down ? "down" : "up", max_nodes, WINDOW, st.height, st.unlinked, st.unlinked_inner);
    sp_free(t);
}

/* ---- window threads ---- */

#define WT_STABLE 64                    /* keys 0..63 and the 64 above the slide never change */
#define WT_WINDOW 20000                 /* all threads': more leaves than one level-1 node holds, so
                                           level-1 nodes empty and go even when one thread runs ahead */

typedef struct {
    sp_t *t;
    int   threads;
} wctx_t;

static size_t wt_key(size_t j, int tid, int threads) { return WT_STABLE + j * (size_t)threads + (size_t)tid; }

static void window_worker(void *arg, int tid)
{
    wctx_t  *c = arg;
    uint64_t s = 0xC0FFEEull * (uint64_t)(tid + 1);
    size_t   top = wt_key(SLIDE, 0, c->threads);         /* the first stable key above */
    sp_kv_t  out[64];
    for (size_t j = 0; j < SLIDE / (size_t)c->threads; j++) {
        size_t i = wt_key(j, tid, c->threads);
        CHECK(sp_put_u64(c->t, key_of(i), i) == 1, "window threads: put %zu", i);
        if (j >= WT_WINDOW / (size_t)c->threads) {
            size_t gone = wt_key(j - WT_WINDOW / (size_t)c->threads, tid, c->threads);
            CHECK(sp_del_u64(c->t, key_of(gone)) == 1, "window threads: delete %zu", gone);
        }
        uint64_t r = rnd(&s), v = ~0ull;
        size_t   stable = r % 2 ? r / 2 % WT_STABLE : top + r / 2 % WT_STABLE;
        CHECK(sp_get_u64(c->t, key_of(stable), &v) == 1 && v == stable, "window threads: stable key %zu lost", stable);
        if (r % 16 == 0) {                               /* a scan from a stable key at the bottom, across the window */
            size_t from = r / 16 % WT_STABLE, got = sp_scan_u64(c->t, key_of(from), out, 64);
            CHECK(got == 64, "window threads: a scan from %zu found %zu keys", from, got);
            for (size_t k = 0; k < got; k++) {
                CHECK(k == 0 || out[k - 1].key < out[k].key, "window threads: a scan out of order at %zu", k);
                if (from + k < WT_STABLE) CHECK(out[k].key == key_of(from + k), "window threads: a scan missed stable key %zu", from + k);
            }
        }
    }
}

static void window_threads(void)
{
    wctx_t c = {sp_new(NULL, NULL), THREADS};
    size_t top = wt_key(SLIDE, 0, c.threads);
    for (size_t i = 0; i < WT_STABLE; i++) {
        sp_put_u64(c.t, key_of(i), i);
        sp_put_u64(c.t, key_of(top + i), top + i);
    }
    test_parallel(THREADS, window_worker, &c);
    sp_stats_t st;
    char       err[200];
    CHECK(sp_check(c.t, &st, err, sizeof err) == 0, "window threads: %s", err);
    CHECK(st.keys == 2 * WT_STABLE + (size_t)WT_WINDOW / THREADS * THREADS, "window threads: %zu keys", st.keys);
    CHECK(nodes_of(&st) <= 2 * (2 * WT_STABLE + WT_WINDOW) / (SP_CAP / 2) + 16, "window threads: %zu nodes", nodes_of(&st));
    CHECK(st.unlinked_inner > 0, "window threads: no internal node was unlinked");
    printf("  window threads: %zu keys in %zu nodes, height %u, unlinked %zu leaves and %zu internal nodes\n",
           st.keys, nodes_of(&st), st.height, st.unlinked, st.unlinked_inner);
    sp_free(c.t);
}

int main(void)
{
    printf("SP_CAP=%zu\n", (size_t)SP_CAP);
    run("asc",    P_ASC);
    run("desc",   P_DESC);
    run("random", P_RANDOM);
    sparse();
    skeys = malloc(SLIDE * sizeof *skeys);
    for (size_t i = 0; i < SLIDE; i++) snprintf(skeys[i], sizeof skeys[i], "tenant/7/event/%08zu", i);
    window(0, 0);
    window(0, 1);
    window(1, 0);
    window(1, 1);
    free(skeys);
    window_threads();
    /* small key spaces so the delete phases really empty leaves; one big run for depth */
    for (int round = 0; round < 4; round++) churn(6000, 1000003ull * (uint64_t)round);
    churn(60000, 77);
    ebr_quiesce();
    mem_stats_t ms;
    mem_stats(&ms);
    CHECK(ms.live == 0, "%zu nodes not returned to the arena", ms.live);
    return TEST_DONE();
}
