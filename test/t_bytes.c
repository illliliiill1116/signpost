/*
 * t_bytes.c -- byte-string keys (docs/keys.md) against a sorted reference: keys that are prefixes of each
 * other, trailing and embedded zero bytes (equal heads), keys that start with 8 x 0xFF (the head of
 * +infinity), long shared prefixes (many equal heads), lengths 1 and 255; inserts, updates (the old
 * record retired), deletes down to empty, scans, sp_check (one owner per key copy) after each phase;
 * then threads writing their own keys while reading any thread's under sp_pin, records retired through
 * sp_retire, whose free function checks it runs outside any operation and calls signpost itself.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "test.h"

typedef struct {
    uint64_t id;
    uint16_t len;
    uint8_t  k[];
} rec_t;

static sp_key_ref key_of(uint64_t v, void *ctx)
{
    (void)ctx;
    const rec_t *r = (const rec_t *)(uintptr_t)v;
    return (sp_key_ref){r->k, r->len};
}

static uint64_t mk(const uint8_t *k, size_t len, uint64_t id)
{
    rec_t *r = malloc(sizeof *r + len);
    r->id = id;
    r->len = (uint16_t)len;
    memcpy(r->k, k, len);
    return (uint64_t)(uintptr_t)r;
}
static void free_rec(uint64_t v) { free((void *)(uintptr_t)v); }

typedef struct {
    uint8_t len;
    uint8_t b[255];
} bkey_t;

static int kcmp(const bkey_t *a, const bkey_t *b)
{
    size_t m = a->len < b->len ? a->len : b->len;
    int    c = memcmp(a->b, b->b, m);
    return c ? c : (a->len > b->len) - (a->len < b->len);
}
static int kcmp_v(const void *a, const void *b) { return kcmp(a, b); }

static uint64_t rs = 0x2545F4914F6CDD1Dull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }

/* one key of a kind; `pool` (n keys) supplies prefixes and extensions */
static void gen(bkey_t *k, const bkey_t *pool, size_t n)
{
    unsigned kind = rnd() % 7;
    if (kind >= 5 && !n) kind = 0;
    switch (kind) {
    case 0:                                                     /* random, any length */
        k->len = (uint8_t)(1 + rnd() % 255);
        for (int i = 0; i < k->len; i++) k->b[i] = (uint8_t)rnd();
        break;
    case 1:                                                     /* a long shared prefix: equal heads */
        k->len = (uint8_t)(40 + rnd() % 30);
        memset(k->b, 'P', 40);
        for (int i = 40; i < k->len; i++) k->b[i] = (uint8_t)('a' + rnd() % 3);
        break;
    case 2:                                                     /* short, with zero bytes: "ab", "ab\0", ... */
        k->len = (uint8_t)(1 + rnd() % 10);
        for (int i = 0; i < k->len; i++) k->b[i] = rnd() % 3 ? 0 : (uint8_t)('a' + rnd() % 2);
        break;
    case 3:                                                     /* 8 x 0xFF first: the head of +infinity */
        k->len = (uint8_t)(8 + rnd() % 12);
        memset(k->b, 0xFF, 8);
        for (int i = 8; i < k->len; i++) k->b[i] = rnd() % 2 ? 0xFF : (uint8_t)rnd();
        break;
    case 4:                                                     /* the extreme lengths */
        k->len = rnd() % 2 ? 1 : 255;
        for (int i = 0; i < k->len; i++) k->b[i] = (uint8_t)(rnd() % 4);
        break;
    case 5: {                                                   /* a prefix of a key we have */
        const bkey_t *p = &pool[rnd() % n];
        *k = *p;
        k->len = (uint8_t)(1 + rnd() % p->len);
        break;
    }
    default: {                                                  /* an extension of a key we have */
        const bkey_t *p = &pool[rnd() % n];
        *k = *p;
        unsigned add = 1 + rnd() % 12;
        if (k->len + add > 255) add = 255 - k->len;
        if (!add) { k->len = 1; break; }
        for (unsigned i = 0; i < add; i++) k->b[k->len + i] = rnd() % 2 ? 0 : (uint8_t)rnd();
        k->len = (uint8_t)(k->len + add);
        break;
    }
    }
}

static void check_tree(sp_t *t, const char *what)
{
    char err[256] = "";
    sp_stats_t st;
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "%s: %s", what, err);
}

/* every key in ks[0..n) (sorted, distinct) present with a record holding it; probes in absent[] absent; scans */
static void check_all(sp_t *t, const bkey_t *ks, size_t n, const bkey_t *absent, size_t na, const char *what)
{
    for (size_t i = 0; i < n; i++) {
        uint64_t v = 0;
        int      r = sp_get(t, ks[i].b, ks[i].len, &v);
        CHECK(r == 1, "%s: key %zu (len %u) missing", what, i, ks[i].len);
        if (r == 1) {
            const rec_t *rec = (const rec_t *)(uintptr_t)v;
            CHECK(rec->len == ks[i].len && !memcmp(rec->k, ks[i].b, rec->len), "%s: key %zu: wrong record", what, i);
        }
    }
    for (size_t i = 0; i < na; i++) {
        const bkey_t *k = &absent[i];
        bkey_t *hit = bsearch(k, ks, n, sizeof *ks, kcmp_v);
        if (!hit) CHECK(sp_get(t, k->b, k->len, NULL) == 0, "%s: absent key %zu found", what, i);
    }
    /* scans: from the start, from present keys, from absent keys */
    uint64_t vals[200];
    for (int s = 0; s < 60; s++) {
        bkey_t from = {0};
        size_t first;                                           /* the model's first index >= from */
        if (s == 0 || (!(s % 2 && n) && !na)) {                /* (no absent keys: from the start) */
            first = 0;
        } else if (s % 2 && n) {
            from = ks[rnd() % n];
            first = (size_t)((const bkey_t *)bsearch(&from, ks, n, sizeof *ks, kcmp_v) - ks);
        } else {
            from = absent[rnd() % na];
            first = 0;
            while (first < n && kcmp(&ks[first], &from) < 0) first++;
        }
        size_t want = n - first < 200 ? n - first : 200;
        size_t got  = sp_scan(t, from.b, from.len, vals, 200);
        CHECK(got == want, "%s: scan %d: %zu values, expected %zu", what, s, got, want);
        for (size_t i = 0; i < got && i < want; i++) {
            const rec_t *rec = (const rec_t *)(uintptr_t)vals[i];
            CHECK(rec->len == ks[first + i].len && !memcmp(rec->k, ks[first + i].b, rec->len),
                  "%s: scan %d: value %zu out of order", what, s, i);
        }
    }
}

/* sort and drop duplicates */
static size_t uniq(bkey_t *ks, size_t n)
{
    qsort(ks, n, sizeof *ks, kcmp_v);
    size_t m = 0;
    for (size_t i = 0; i < n; i++)
        if (!m || kcmp(&ks[m - 1], &ks[i])) ks[m++] = ks[i];
    return m;
}

#define N  30000
#define NA 3000

static void test_single(void)
{
    sp_t  *t  = sp_new(key_of, NULL);
    bkey_t *ks = malloc(N * sizeof *ks), *absent = malloc(NA * sizeof *absent);
    for (size_t i = 0; i < N; i++) gen(&ks[i], ks, i);
    for (size_t i = 0; i < NA; i++) gen(&absent[i], ks, N);

    /* inserts, with duplicates: the second put of a key is an update that hands back the old record */
    size_t inserted = 0;
    for (size_t i = 0; i < N; i++) {
        uint64_t old = 0, v = mk(ks[i].b, ks[i].len, i);
        int      r   = sp_put(t, ks[i].b, ks[i].len, v, &old);
        CHECK(r == 0 || r == 1, "put %zu: %d", i, r);
        if (r == 1) inserted++;
        if (r == 0) sp_retire(t, old, free_rec);
        if (i % 5000 == 4999) check_tree(t, "inserting");
    }
    size_t n = uniq(ks, N);
    CHECK(inserted == n, "%zu inserted, %zu distinct", inserted, n);
    char err[256] = "";
    sp_stats_t st;
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "after inserts: %s", err);
    printf("  distinct keys %zu  height %u  nodes/level:", n, st.height);
    for (unsigned l = 0; l < st.height; l++) printf(" %zu", st.nodes[l]);
    printf("\n");
    check_all(t, ks, n, absent, NA, "after inserts");

    /* bad keys */
    uint8_t big[256] = {0};
    CHECK(sp_put(t, big, 0, 1, NULL) == -1 && sp_put(t, big, 256, 1, NULL) == -1, "length 0 and 256 rejected");
    CHECK(sp_get(t, big, 0, NULL) == -1 && sp_del(t, big, 256, NULL) == -1);

    /* putting the value already there: an update that hands back that same value (not to be retired) */
    for (size_t i = 0; i < n; i += 97) {
        uint64_t v = 0, old = 0;
        CHECK(sp_get(t, ks[i].b, ks[i].len, &v) == 1, "get %zu", i);
        CHECK(sp_put(t, ks[i].b, ks[i].len, v, &old) == 0 && old == v, "same value again %zu", i);
    }
    check_all(t, ks, n, absent, NA, "after same-value puts");

    /* updates: every key gets a new record */
    for (size_t i = 0; i < n; i += 3) {
        uint64_t old = 0;
        CHECK(sp_put(t, ks[i].b, ks[i].len, mk(ks[i].b, ks[i].len, N + i), &old) == 0, "update %zu", i);
        sp_retire(t, old, free_rec);
    }
    check_all(t, ks, n, absent, NA, "after updates");

    /* delete half, then the rest */
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (rnd() % 2) {
            uint64_t old = 0;
            CHECK(sp_del(t, ks[i].b, ks[i].len, &old) == 1, "delete %zu", i);
            CHECK(sp_del(t, ks[i].b, ks[i].len, NULL) == 0, "delete %zu twice", i);
            sp_retire(t, old, free_rec);
        } else {
            ks[m++] = ks[i];
        }
    }
    check_tree(t, "after deleting half");
    check_all(t, ks, m, absent, NA, "after deleting half");
    for (size_t i = 0; i < m; i++) {
        uint64_t old = 0;
        CHECK(sp_del(t, ks[i].b, ks[i].len, &old) == 1, "delete rest %zu", i);
        sp_retire(t, old, free_rec);
    }
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "empty: %s", err);
    printf("  emptied: unlinked %zu leaves\n", st.unlinked);
    uint64_t v;
    CHECK(sp_scan(t, NULL, 0, &v, 1) == 0, "empty tree scans nothing");
    sp_free(t);
    free(ks);
    free(absent);
}

/*
 * Leaf prefixes (docs/leaf.md P2): groups of keys under prefixes of different lengths, so that leaves
 * inside a group share long prefixes; deleting whole groups empties runs of leaves, whose left neighbours
 * absorb their ranges and must shorten their prefix (node_leaf_heads_widen) while keeping every key.
 */
static void test_prefixes(void)
{
    enum { G = 24, PER = 1500 };
    sp_t   *t  = sp_new(key_of, NULL);
    bkey_t *ks = malloc(G * PER * sizeof *ks);
    size_t  n  = 0;
    for (int g = 0; g < G; g++)
        for (int i = 0; i < PER; i++, n++) {
            bkey_t *k = &ks[n];
            int     p = 2 + g % 5 * 9;                         /* group prefix: 2 to 38 bytes */
            k->len = (uint8_t)(p + 4 + rnd() % 12);
            k->b[0] = (uint8_t)('A' + g);
            for (int j = 1; j < p; j++) k->b[j] = (uint8_t)('a' + (g * 7 + j) % 26);
            for (int j = p; j < k->len; j++) k->b[j] = (uint8_t)rnd();
            sp_put(t, k->b, k->len, mk(k->b, k->len, n), NULL);
        }
    n = uniq(ks, n);
    check_tree(t, "prefixes");
    check_all(t, ks, n, ks, 0, "prefixes");
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {                       /* every other group goes */
        if ((ks[i].b[0] - 'A') % 2) {
            uint64_t old = 0;
            CHECK(sp_del(t, ks[i].b, ks[i].len, &old) == 1, "prefixes: delete %zu", i);
            sp_retire(t, old, free_rec);
        } else {
            ks[m++] = ks[i];
        }
    }
    sp_stats_t st;
    char err[256] = "";
    CHECK(sp_check(t, &st, err, sizeof err) == 0, "prefixes, groups deleted: %s", err);
    CHECK(st.unlinked > 0, "prefixes: no leaf was unlinked");
    check_all(t, ks, m, ks, 0, "prefixes, groups deleted");
    for (size_t i = 0; i < m; i++) {                       /* new keys between the survivors: the widened leaves take them */
        bkey_t k = ks[i];
        k.b[k.len - 1] ^= 0x55;
        if (bsearch(&k, ks, m, sizeof *ks, kcmp_v)) continue;
        sp_put(t, k.b, k.len, mk(k.b, k.len, i), NULL);
        uint64_t v;
        CHECK(sp_get(t, k.b, k.len, &v) == 1, "prefixes: reinsert %zu", i);
    }
    check_tree(t, "prefixes, reinserted");
    printf("  prefixes: %zu keys in %d groups, unlinked %zu leaves\n", n, G, st.unlinked);
    uint64_t vals[256];
    size_t got;
    while ((got = sp_scan(t, NULL, 0, vals, 256)) > 0)     /* empty it, retiring the records */
        for (size_t i = 0; i < got; i++) {
            const rec_t *r = (const rec_t *)(uintptr_t)vals[i];
            uint64_t old;
            if (sp_del(t, r->k, r->len, &old) == 1) sp_retire(t, old, free_rec);
        }
    sp_free(t);
    free(ks);
}

/* threads: each writes its own keys (new records, the old ones retired) and reads them back */
#define T  6
#define PER 4000
typedef struct {
    sp_t  *t;
    bkey_t *ks;                                                  /* T * PER keys, thread i owns [i * PER, (i+1) * PER) */
} conc_t;

/* a free function that may call signpost, as sp_retire allows: it runs outside any operation or pin */
static sp_t *conc_tree;
static void free_rec_reentrant(uint64_t v)
{
    CHECK(ebr_my_slot && !ebr_inside(), "free_fn inside an operation or pin");
    const rec_t *r = (const rec_t *)(uintptr_t)v;
    uint64_t x;
    if (conc_tree) sp_get(conc_tree, r->k, r->len, &x);
    free_rec(v);
}

static void worker(void *arg, int tid)
{
    conc_t *c = arg;
    bkey_t  *mine = c->ks + (size_t)tid * PER;
    uint64_t s = 0x9E3779B97F4A7C15ull * (uint64_t)(tid + 1);
    for (int round = 0; round < 6; round++) {
        for (size_t i = 0; i < PER; i++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            bkey_t *k = &mine[s % PER];
            uint64_t old = 0;
            int r;
            switch (s >> 62) {
            case 0:
            case 1:
                r = sp_put(c->t, k->b, k->len, mk(k->b, k->len, s), &old);
                if (r == 0) sp_retire(c->t, old, free_rec_reentrant);
                break;
            case 2: {                                       /* any thread's key: its record may be retired at once */
                const bkey_t *o = &c->ks[(s >> 8) % ((size_t)T * PER)];
                uint64_t v;
                sp_pin();
                if (sp_get(c->t, o->b, o->len, &v) == 1) {
                    const rec_t *rec = (const rec_t *)(uintptr_t)v;
                    CHECK(rec->len == o->len && !memcmp(rec->k, o->b, o->len), "thread %d: wrong record", tid);
                }
                sp_unpin();
                break;
            }
            default:
                if (sp_del(c->t, k->b, k->len, &old) == 1) sp_retire(c->t, old, free_rec_reentrant);
                break;
            }
        }
    }
}

static void test_threads(void)
{
    conc_t c = {sp_new(key_of, NULL), malloc((size_t)T * PER * sizeof(bkey_t))};
    conc_tree = c.t;
    size_t total = 0;
    bkey_t *all = malloc((size_t)T * PER * 2 * sizeof *all);
    while (total < (size_t)T * PER) {                           /* distinct keys, shuffled out to the threads */
        size_t want = (size_t)T * PER - total;
        for (size_t i = 0; i < 2 * want; i++) gen(&all[total + i], all, total + i);
        total = uniq(all, total + 2 * want);
        if (total > (size_t)T * PER) total = (size_t)T * PER;
    }
    for (size_t i = total; i > 1; i--) { size_t j = rnd() % i; bkey_t x = all[i - 1]; all[i - 1] = all[j]; all[j] = x; }
    memcpy(c.ks, all, (size_t)T * PER * sizeof(bkey_t));
    test_parallel(T, worker, &c);
    check_tree(c.t, "after threads");
    /* drain: every record still in the tree */
    for (size_t i = 0; i < (size_t)T * PER; i++) {
        uint64_t old;
        if (sp_del(c.t, c.ks[i].b, c.ks[i].len, &old) == 1) free_rec(old);
    }
    check_tree(c.t, "drained");
    ebr_quiesce();                                              /* the free functions call into c.t */
    conc_tree = NULL;
    sp_free(c.t);
    free(c.ks);
    free(all);
}

int main(void)
{
    printf("SP_CAP=%zu SP_ICAP=%zu SP_MAX_HEIGHT=%d\n", (size_t)SP_CAP, (size_t)SP_ICAP, (int)SP_MAX_HEIGHT);
    test_single();
    test_prefixes();
    test_threads();
    ebr_quiesce();
    mem_stats_t ms;
    mem_stats(&ms);
    CHECK(ms.live == 0, "%zu nodes not returned", ms.live);
    return TEST_DONE();
}
