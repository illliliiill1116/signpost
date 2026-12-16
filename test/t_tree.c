/* L3: single-threaded put/get with splits and growth, against a sorted-array model */
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "test.h"

static uint64_t rng_state = 0x243F6A8885A308D3ull;
static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

#define N 20000

typedef struct {
    uint64_t *k;
    uint64_t *v;
    size_t    n;
} model_t;

static size_t model_lb(const model_t *m, uint64_t key)
{
    size_t lo = 0, hi = m->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (m->k[mid] < key) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static int model_put(model_t *m, uint64_t key, uint64_t val)
{
    size_t p = model_lb(m, key);
    if (p < m->n && m->k[p] == key) { m->v[p] = val; return 0; }
    memmove(m->k + p + 1, m->k + p, (m->n - p) * sizeof *m->k);
    memmove(m->v + p + 1, m->v + p, (m->n - p) * sizeof *m->v);
    m->k[p] = key; m->v[p] = val; m->n++;
    return 1;
}

static void verify(sp_t *t, const model_t *m, const char *what)
{
    char err[200];
    sp_stats_t st;
    if (sp_check(t, &st, err, sizeof err)) { CHECK(0, "%s: %s", what, err); return; }
    CHECK(st.keys == m->n, "%s: tree has %zu keys, model %zu", what, st.keys, m->n);

    for (size_t i = 0; i < m->n; i++) {
        uint64_t v = ~0ull;
        CHECK(sp_get_u64(t, m->k[i], &v) == 1 && v == m->v[i], "%s: get %llu", what, (unsigned long long)m->k[i]);
        /* neighbours that are absent in the model must be absent in the tree */
        uint64_t a = m->k[i] + 1;
        if (sp_key_valid(KK(a)) && (i + 1 == m->n || m->k[i + 1] != a))
            CHECK(sp_get_u64(t, a, NULL) == 0, "%s: phantom %llu", what, (unsigned long long)a);
    }
}

/* key generators */
typedef uint64_t (*gen_fn)(size_t i);
static uint64_t g_asc(size_t i)     { return (uint64_t)(3 * (i + 1)); }
static uint64_t g_desc(size_t i)    { return (uint64_t)(3 * (N - i)); }
static uint64_t g_dense(size_t i)   { (void)i; return (uint64_t)(1 + rnd() % (N / 2)); }              /* many updates */
static uint64_t g_sparse(size_t i)  { (void)i; return (uint64_t)(1 + rnd() % (UINT64_MAX - 1)); }     /* whole key space */
static uint64_t g_cluster(size_t i) { return (uint64_t)(1 + (i % 10) * (UINT64_MAX / 11) + rnd() % 5000); }

static void run(const char *name, gen_fn gen)
{
    sp_t *t = sp_new(NULL, NULL);
    model_t m = {malloc(N * sizeof(uint64_t)), malloc(N * sizeof(uint64_t)), 0};
    for (size_t i = 0; i < N; i++) {
        uint64_t key = gen(i);
        uint64_t val = rnd();
        int want = model_put(&m, key, val);
        int got = sp_put_u64(t, key, val);
        CHECK(got == want, "%s: put #%zu key %llu returned %d, want %d", name, i, (unsigned long long)key, got, want);
        if (i % 1999 == 0) {
            char err[200];
            CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s: after %zu ops: %s", name, i, err);
        }
    }
    verify(t, &m, name);
    sp_stats_t st;
    sp_check(t, &st, (char[200]){0}, 200);
    printf("%-8s keys=%zu height=%u nodes/level:", name, st.keys, st.height);
    for (unsigned l = 0; l < st.height; l++) printf(" %zu", st.nodes[l]);
    printf("\n");
    free(m.k); free(m.v);
    sp_free(t);
}

static void test_edges(void)
{
    sp_t *t = sp_new(NULL, NULL);
    uint64_t v;
    /* 0 and UINT64_MAX are keys like any other (the fences are sentinels apart from keys, key.h) */
    CHECK(sp_get_u64(t, ((uint64_t)0), &v) == 0 && sp_get_u64(t, UINT64_MAX, &v) == 0, "empty tree");
    CHECK(sp_put_u64(t, ((uint64_t)0), 1) == 1 && sp_put_u64(t, UINT64_MAX, 2) == 1, "the extreme keys go in");
    CHECK(sp_get_u64(t, ((uint64_t)0), &v) == 1 && v == 1 && sp_get_u64(t, UINT64_MAX, &v) == 1 && v == 2);
    CHECK(sp_del_u64(t, ((uint64_t)0)) == 1 && sp_del_u64(t, UINT64_MAX) == 1, "and come out");
    CHECK(sp_get_u64(t, 5, &v) == 0, "empty tree");
    CHECK(sp_put_u64(t, 1, 10) == 1 && sp_put_u64(t, UINT64_MAX - 1, 20) == 1);
    CHECK(sp_get_u64(t, 1, &v) == 1 && v == 10);
    CHECK(sp_get_u64(t, UINT64_MAX - 1, &v) == 1 && v == 20);
    CHECK(sp_put_u64(t, 1, 11) == 0 && sp_get_u64(t, 1, &v) == 1 && v == 11);
    CHECK(sp_get_u64(t, 1, NULL) == 1, "val may be NULL");
    sp_free(t);
}

/* tree ids: a node's owner names its tree, so no two live trees share one, however many came and went */
static void test_ids(void)
{
    sp_t *keep = sp_new(NULL, NULL);
    sp_put_u64(keep, 1, 1);
    for (unsigned i = 0; i < 70000; i++) {
        sp_t *t = sp_new(NULL, NULL);
        CHECK(t->id != 0 && t->id != keep->id, "tree %u got id %u (kept tree: %u)", i, t->id, keep->id);
        sp_free(t);
        if (test_errs) break;
    }
    sp_free(keep);
}

int main(void)
{
    printf("SP_CAP=%zu SP_MAX_HEIGHT=%d\n", (size_t)SP_CAP, (int)SP_MAX_HEIGHT);
    test_edges();
    test_ids();
    run("asc",     g_asc);
    run("desc",    g_desc);
    run("dense",   g_dense);
    run("sparse",  g_sparse);
    run("cluster", g_cluster);
    return TEST_DONE();
}
