/*
 * L6: delete (and unlinking of emptied leaves).
 *
 *   single thread  insert N keys, delete them in three patterns against a
 *                  sorted-array model, checking the structure along the way.
 *                  Deleting everything must leave exactly one leaf per level-1
 *                  node: a leaf that empties is unlinked unless it is the first
 *                  child of its parent (SP_FEAT_UNLINK).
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
        CHECK(st.nodes[0] == st.nodes[1], "%s: %zu leaves under %zu parents: empty leaves were not unlinked",
              what, st.nodes[0], st.nodes[1]);
        CHECK(st.unlinked > 0, "%s: nothing was unlinked", what);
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
    structure(t, present, N, "all deleted", SP_FEAT_UNLINK);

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

int main(void)
{
    printf("SP_CAP=%zu SP_FEAT_UNLINK=%d\n", (size_t)SP_CAP, SP_FEAT_UNLINK);
    run("asc",    P_ASC);
    run("desc",   P_DESC);
    run("random", P_RANDOM);
    /* small key spaces so the delete phases really empty leaves; one big run for depth */
    for (int round = 0; round < 4; round++) churn(6000, 1000003ull * (uint64_t)round);
    churn(60000, 77);
    ebr_quiesce();
    mem_stats_t ms;
    mem_stats(&ms);
    CHECK(ms.live == 0, "%zu nodes not returned to the arena", ms.live);
    return TEST_DONE();
}
