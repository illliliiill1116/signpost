/*
 * L4: concurrent put/get. Workers mix inserts with reads of keys that are
 * known to be in the tree (published through `done`), so a read that misses or
 * returns a wrong value is a real bug, not a race in the test.
 *
 *   tail      all threads take the next key from one counter: a hot right edge,
 *             constant splits at the same place, root growth from an empty tree
 *   shuffled  the same key set in random order: splits spread over the tree
 *   update    every key exists; threads overwrite random keys while others read
 *
 * Values encode (key, writer): v = key * 8 + tid % 8, so any value read back
 * can be checked without knowing which write won.
 */
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "test.h"

#define THREADS 6

typedef struct {
    sp_t     *t;
    size_t    n;
    uint8_t  *done;        /* done[i] = key(i) is in the tree (release/acquire) */
    uint32_t *order;       /* shuffled mode: the i-th key to insert */
    size_t    next;        /* work counter */
    int       mode;
    size_t    updates;     /* update mode: ops per thread */
} ctx_t;

enum { M_TAIL, M_SHUFFLED, M_UPDATE };

static uint64_t key_of(size_t i) { return (uint64_t)(3 * i + 1); }

static uint64_t rnd(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

static void read_check(ctx_t *c, size_t i, const char *what)
{
    uint64_t key = key_of(i);
    uint64_t v = 0;
    int r = sp_get_u64(c->t, key, &v);
    CHECK(r == 1, "%s: published key %llu missing", what, (unsigned long long)key);
    if (r) CHECK((v >> 3) == key && (v & 7) < THREADS, "%s: key %llu has value %llu", what,
                 (unsigned long long)key, (unsigned long long)v);
}

static void worker(void *arg, int tid)
{
    ctx_t   *c = arg;
    uint64_t s = 0x9E3779B97F4A7C15ull * (uint64_t)(tid + 1);

    if (c->mode == M_UPDATE) {
        for (size_t op = 0; op < c->updates; op++) {
            size_t i = rnd(&s) % c->n;
            if (op & 1) {
                CHECK(sp_put_u64(c->t, key_of(i), key_of(i) * 8 + (uint64_t)tid % 8) == 0, "update of an existing key");
            } else {
                read_check(c, i, "update");
            }
        }
        return;
    }

    for (;;) {
        size_t w = __atomic_fetch_add(&c->next, 1, __ATOMIC_RELAXED);
        if (w >= c->n) break;
        size_t i = c->mode == M_TAIL ? w : c->order[w];
        CHECK(sp_put_u64(c->t, key_of(i), key_of(i) * 8 + (uint64_t)tid % 8) == 1, "fresh key %zu", i);
        __atomic_store_n(&c->done[i], 1, __ATOMIC_RELEASE);

        for (int r = 0; r < 3; r++) {
            size_t j = c->mode == M_TAIL ? rnd(&s) % (w + 1) : rnd(&s) % c->n;
            if (__atomic_load_n(&c->done[j], __ATOMIC_ACQUIRE)) read_check(c, j, "mixed");
        }
    }
}

static void verify(ctx_t *c, const char *name)
{
    char err[200];
    sp_stats_t st;
    if (sp_check(c->t, &st, err, sizeof err)) { CHECK(0, "%s: %s", name, err); return; }
    CHECK(st.keys == c->n, "%s: %zu keys in the tree, expected %zu", name, st.keys, c->n);
    for (size_t i = 0; i < c->n; i++) read_check(c, i, name);
    for (size_t i = 0; i < c->n; i += 97) CHECK(sp_get_u64(c->t, key_of(i) + 1, NULL) == 0, "%s: phantom after %zu", name, i);
    printf("%-9s keys=%zu height=%u nodes/level:", name, st.keys, st.height);
    for (unsigned l = 0; l < st.height; l++) printf(" %zu", st.nodes[l]);
    printf("\n");
}

int main(int argc, char **argv)
{
    size_t n = argc > 1 ? (size_t)atol(argv[1]) : 30000;
    printf("SP_CAP=%zu threads=%d n=%zu\n", (size_t)SP_CAP, THREADS, n);

    ctx_t c = {.n = n, .done = calloc(n, 1), .order = malloc(n * sizeof(uint32_t))};

    /* rounds, so scheduling luck cannot hide a rare interleaving */
    for (int round = 0; round < 3; round++) {
        c.t = sp_new(NULL, NULL); c.next = 0; c.mode = M_TAIL; memset(c.done, 0, n);
        test_parallel(THREADS, worker, &c);
        verify(&c, "tail");
        sp_free(c.t);
    }

    uint64_t s = 12345;
    for (size_t i = 0; i < n; i++) c.order[i] = (uint32_t)i;
    for (size_t i = n; i > 1; i--) { size_t j = rnd(&s) % i; uint32_t x = c.order[i - 1]; c.order[i - 1] = c.order[j]; c.order[j] = x; }

    for (int round = 0; round < 3; round++) {
        c.t = sp_new(NULL, NULL); c.next = 0; c.mode = M_SHUFFLED; memset(c.done, 0, n);
        test_parallel(THREADS, worker, &c);
        verify(&c, "shuffled");
        if (round == 2) {   /* the same full tree: concurrent overwrite + read */
            c.mode = M_UPDATE; c.updates = n;
            test_parallel(THREADS, worker, &c);
            verify(&c, "update");
        }
        sp_free(c.t);
    }
    free(c.done); free(c.order);
    return TEST_DONE();
}
