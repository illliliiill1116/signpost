/*
 * L7: range scan.
 *
 *   single thread  against a sorted-array model: every start point and length
 *                  class, on a full tree, after heavy deletion (empty and
 *                  unlinked leaves in the middle), and after refilling
 *   concurrent     writers churn the non-stable keys (inserts, deletes, leaf
 *                  unlinks, splits) while scanners run. A scan result must be
 *                  strictly ascending, at or above `from`, carry the right
 *                  values, and contain every stable key in its range. At the end
 *                  a scan of the quiet tree equals the owners' final state.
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
static uint64_t val_of(size_t i) { return key_of(i) * 7; }

/* ---- single thread ---- */

#define N 12000

static void expect_scan(sp_t *t, const uint8_t *present, size_t n, uint64_t from, size_t max, const char *what)
{
    static sp_kv_t out[N + 8];
    size_t got = sp_scan_u64(t, from, out, max);
    size_t g = 0;
    for (size_t i = 0; i < n && g < max; i++) {
        if (!present[i] || key_of(i) < from) continue;
        CHECK(g < got && out[g].key == key_of(i) && out[g].val == val_of(i),
              "%s: from=%llu max=%zu: entry %zu should be key %llu", what, (unsigned long long)from, max, g,
              (unsigned long long)key_of(i));
        if (g >= got) return;
        g++;
    }
    CHECK(got == g, "%s: from=%llu max=%zu: got %zu entries, model has %zu", what, (unsigned long long)from, max, got, g);
}

static void sweep(sp_t *t, const uint8_t *present, size_t n, const char *what, uint64_t *s)
{
    expect_scan(t, present, n, 0, N + 8, what);                       /* everything */
    expect_scan(t, present, n, UINT64_MAX - 1, 10, what);             /* at the very end */
    expect_scan(t, present, n, key_of(n) + 100, 10, what);            /* past the last key */
    CHECK(sp_scan_u64(t, 5, (sp_kv_t[1]){0}, 0) == 0, "max=0");
    CHECK(sp_scan_u64(t, UINT64_MAX, (sp_kv_t[1]){0}, 1) == 0, "from=MAX");
    static const size_t lens[] = {1, 2, 7, 100, 1000, N};
    for (int r = 0; r < 300; r++) {
        size_t i = rnd(s) % n;
        uint64_t from = key_of(i) + (uint64_t)(rnd(s) % 3) - 1;      /* on, just below, just above a key */
        expect_scan(t, present, n, from, lens[rnd(s) % 6], what);
    }
}

static void test_single(void)
{
    uint64_t s = 99;
    sp_t *t = sp_new(NULL, NULL);
    uint8_t *present = calloc(N, 1);
    expect_scan(t, present, N, 0, 10, "empty");
    for (size_t i = 0; i < N; i++) { sp_put_u64(t, key_of(i), val_of(i)); present[i] = 1; }
    sweep(t, present, N, "full", &s);

    /* delete most keys in runs, so leaves in the middle empty out and get unlinked */
    for (size_t i = 0; i < N; i++)
        if ((i / 300) % 4 != 0 && rnd(&s) % 50) { sp_del_u64(t, key_of(i)); present[i] = 0; }
    sp_stats_t st;
    char err[200];
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "%s", err);
    printf("  after deletes: keys=%zu leaves=%zu unlinked=%zu\n", st.keys, st.nodes[0], st.unlinked);
    sweep(t, present, N, "sparse", &s);

    for (size_t i = 0; i < N; i += 3) { sp_put_u64(t, key_of(i), val_of(i)); present[i] = 1; }
    sweep(t, present, N, "refilled", &s);
    sp_free(t);
    free(present);
}

/* ---- concurrent ---- */

#define WRITERS   4
#define SCANNERS  2
#define THREADS   (WRITERS + SCANNERS)
#define STABLE    128                    /* key i is stable iff i % STABLE == STABLE - 1 */
#define PHASE     20000

typedef struct {
    sp_t    *t;
    size_t   n;
    uint8_t *pres;                      /* churn key i: written only by its owner */
    size_t   ops;
    int      scans_done[SCANNERS];
} ctx_t;

static int stable(size_t i) { return i % STABLE == STABLE - 1; }

static void scanner(ctx_t *c, int idx)
{
    uint64_t s = 0xABCDEF ^ (uint64_t)idx;
    sp_kv_t *out = malloc(600 * sizeof *out);
    for (size_t op = 0; op < c->ops / 20; op++) {
        size_t i = rnd(&s) % c->n;
        uint64_t from = key_of(i) + (uint64_t)(rnd(&s) % 3) - 1;
        size_t max = (rnd(&s) % 4 == 0) ? 600 : 1 + rnd(&s) % 100;
        size_t got = sp_scan_u64(c->t, from, out, max);

        for (size_t k = 0; k < got; k++) {
            CHECK(out[k].key >= from, "scan below from");
            CHECK(k == 0 || out[k - 1].key < out[k].key, "scan not ascending at %zu", k);
            CHECK(out[k].key % 3 == 1 && out[k].val == (out[k].key) * 7, "bad pair %llu -> %llu",
                  (unsigned long long)out[k].key, (unsigned long long)out[k].val);
        }
        /* every stable key in [from, last] must be there (to the end of the index if the scan ran dry) */
        uint64_t last = got == max && got ? out[got - 1].key : key_of(c->n);
        size_t first = i > 16 ? i - 16 : 0;
        size_t k = 0;
        for (size_t j = first; j < c->n && key_of(j) <= last; j++) {
            if (!stable(j) || key_of(j) < from) continue;
            while (k < got && out[k].key < key_of(j)) k++;
            CHECK(k < got && out[k].key == key_of(j), "scan from %llu missed stable key %zu", (unsigned long long)from, j);
        }
        c->scans_done[idx]++;
    }
    free(out);
}

static void writer(ctx_t *c, int tid)
{
    uint64_t s = 0x9E3779B97F4A7C15ull * (uint64_t)(tid + 1);
    for (size_t op = 0; op < c->ops; op++) {
        int del_heavy = (op / PHASE) % 2 == 0;
        size_t r = rnd(&s) % c->n;
        size_t i = r - r % WRITERS + (size_t)tid;
        if (i >= c->n || stable(i)) continue;
        if ((int)(rnd(&s) % 100) < (del_heavy ? 99 : 30)) {
            CHECK(sp_del_u64(c->t, key_of(i)) == c->pres[i], "del %zu", i);
            c->pres[i] = 0;
        } else {
            CHECK(sp_put_u64(c->t, key_of(i), val_of(i)) == !c->pres[i], "put %zu", i);
            c->pres[i] = 1;
        }
    }
}

static void worker(void *arg, int tid)
{
    ctx_t *c = arg;
    if (tid < WRITERS) writer(c, tid); else scanner(c, tid - WRITERS);
}

static void test_concurrent(size_t n, int round)
{
    ctx_t c = {.n = n, .pres = calloc(n, 1), .ops = 200000};
    c.t = sp_new(NULL, NULL);
    for (size_t i = 0; i < n; i++) { sp_put_u64(c.t, key_of(i), val_of(i)); c.pres[i] = 1; }
    c.ops += (size_t)round * 1000;   /* shifts the phase boundaries between rounds */
    test_parallel(THREADS, worker, &c);

    char err[200];
    sp_stats_t st;
    if (sp_check(c.t, &st, err, sizeof err)) { CHECK(0, "%s", err); return; }
    expect_scan(c.t, c.pres, n, 0, n + 8, "final");
    printf("  concurrent n=%zu keys=%zu leaves=%zu unlinked=%zu scans=%d+%d\n", n, st.keys, st.nodes[0], st.unlinked,
           c.scans_done[0], c.scans_done[1]);
    sp_free(c.t);
    free(c.pres);
}

int main(void)
{
    printf("SP_CAP=%zu\n", (size_t)SP_CAP);
    test_single();
    for (int r = 0; r < 3; r++) test_concurrent(6000, r);
    ebr_quiesce();
    mem_stats_t ms;
    mem_stats(&ms);
    CHECK(ms.live == 0, "%zu nodes not returned", ms.live);
    return TEST_DONE();
}
