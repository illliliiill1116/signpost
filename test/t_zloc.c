/*
 * The zloc model (hint/models/zloc/). Only meaningful when the tree uses it (SP_HINT=SP_HINT_ZLOC);
 * other builds just say so. Best with a small SP_ZLOC_MIN_LEAVES (the quick and matrix sets use 8).
 *
 * What the lemma cannot show: wrong entries never change results, so a relay that derives a table
 * badly (a halved pair whose boundary moved down, a sub-table cut at the wrong bucket, one moved
 * into the wrong half) would only cost speed and stay invisible. Here the tree grows, appends, and
 * slides a window, which makes zloc relay its tables (halve the top table, extend it, drop what is
 * below a window, halve and extend sub-tables), while it must never build again after the seed.
 * Then, quiescent, every table must be well formed and every entry must name a node of this tree
 * whose lo is at or below every key the entry can send to it (live nodes when nothing was deleted).
 */
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "test.h"

#if SP_HINT == SP_HINT_ZLOC
static uint64_t rnd(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

typedef struct { size_t tables, entries, named, subs, deeper; uint64_t bytes; unsigned depth; } census_t;

static size_t tbytes(uint64_t nb, int has_lens)            /* a top table carries its lens, so does a deeper one */
{
    return (sizeof(zloc_tab_t) + nb * sizeof(uint64_t) + (has_lens ? sizeof(zloc_lens_t) : 0) + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1);
}

static const zloc_lens_t *g_lens;                           /* the lens of the table being checked */

/*
 * What a phase can claim of every entry. ANY: deletes free leaves, so an entry may name a node that died
 * and was used again. LIVE: it names a live leaf; a relay may have read a leaf's range before a shift
 * moved its start up (zloc.h: a relay misses later events), so that start may be above the entry's keys.
 * STARTS: also at or below them; holds where no relay or repair ran since a fit, the events alone.
 */
enum { ANY, LIVE, STARTS };

/* node i, if live, starts at or below kp (as far as `claim` goes); returns 1 if it was live */
static int starts_below(sp_t *t, uint32_t i, uint64_t kp, int claim, const char *what, uint64_t at)
{
    node_t *n = node_from_index(i);
    hint_node_t nn;
    if (!n) return 0;
    int ok = sp_node_read(t, n, &nn);
    CHECK(ok || claim == ANY, "%s at %llx: names a node that is not live", what, (unsigned long long)at);
    if (!ok) return 0;
    if (claim == ANY) return 1;
    CHECK(nn.level == 0, "%s at %llx: names a node above the leaves", what, (unsigned long long)at);
    CHECK(claim < STARTS || zloc_proj_lens(g_lens, nn.lo) <= kp, "%s at %llx: names a node that starts at %llx, above %llx", what,
          (unsigned long long)at, (unsigned long long)zloc_proj_lens(g_lens, nn.lo), (unsigned long long)kp);
    return 1;
}

/* a table serving the keys [lo, hi) of its parent (the top table: its own range), projected with `lens` */
static void check_tab(sp_t *t, const zloc_tab_t *tab, const zloc_lens_t *lens, uint64_t lo, uint64_t hi, unsigned depth, int top,
                      int claim, census_t *c)
{
    c->tables++;
    c->bytes += tbytes(tab->nbuckets, !tab->depth || tab->lens_off);
    if (depth > c->depth) c->depth = depth;
    CHECK(tab->nbuckets > 0, "table without buckets");
    if (!top && tab->lens_off) {                            /* a deeper lens: its own projections, any of them can reach it */
        lens = zloc_lens(tab);
        c->deeper++;
        CHECK(lens->offset == tab->lens_off, "a deeper lens at offset %u in a table that says %u", lens->offset, tab->lens_off);
        CHECK(!hent_is_sub(tab->below), "below entry is a pointer");
        starts_below(t, hent_leaf(tab->below), 0, ANY, "below", tab->base);
        lo = tab->base;
        hi = UINT64_MAX;
    } else if (!top) {
        CHECK(tab->base >= lo || tab->base + (tab->nbuckets << tab->shift) > lo, "sub-table at %llx lies below its bucket [%llx, %llx)",
              (unsigned long long)tab->base, (unsigned long long)lo, (unsigned long long)hi);
        CHECK(tab->base < hi, "sub-table at %llx starts past its bucket [%llx, %llx)", (unsigned long long)tab->base,
              (unsigned long long)lo, (unsigned long long)hi);
        CHECK(!hent_is_sub(tab->below), "below entry is a pointer");
        g_lens = lens;
        c->named += starts_below(t, hent_leaf(tab->below), tab->base > lo ? lo : tab->base, claim, "below", tab->base);
    }
    for (uint64_t b = 0; b < tab->nbuckets; b++) {
        uint64_t s = tab->base + (b << tab->shift), e = tab->entry[b];
        uint64_t end = s + ((uint64_t)1 << tab->shift);
        c->entries++;
        if (hent_is_sub(e)) {
            c->subs++;
            /* keys of this bucket that reach it: [max(s, lo), min(end, hi)), or past its range up to hi for the last one */
            uint64_t klo = s > lo ? s : lo, khi = b == tab->nbuckets - 1 && !top ? hi : (end < hi ? end : hi);
            check_tab(t, hent_sub_ptr(e), lens, klo, khi, depth + 1, 0, claim, c);
            continue;
        }
        g_lens = lens;
        uint64_t first = s > lo ? s : lo;                   /* the smallest key the bucket can get */
        if (first >= hi) continue;                          /* a bucket of a cut table no key reaches */
        c->named += starts_below(t, hent_leaf(e), first, claim, "leaf field", s);
        if (hent_next_at(e)) {
            uint64_t nf = s + (hent_next_at(e) << hent_unit_shift(tab->shift));
            c->named += starts_below(t, hent_next(e), nf > first ? nf : first, claim, "next field", s);
        }
    }
}

static census_t check_model(sp_t *t, int claim, int dense, const char *phase)
{
    hint_zloc_t *h = &t->hint;
    census_t c = {0};
    const zloc_tab_t *top = h->top;
    CHECK(top, "%s: no table", phase);
    if (!top) return c;
    check_tab(t, top, zloc_lens(top), top->base, top->base + (top->nbuckets << top->shift), 0, 1, claim, &c);
    if (dense) CHECK(c.named > c.entries / 4, "%s: the tables name almost nothing (%zu of %zu entries)", phase, c.named, c.entries);
    hint_stats_t st;
    hint_zloc_stats(h, &st);
    CHECK(c.bytes == st.bytes, "%s: %llu bytes reported, %llu in the tables", phase,
          (unsigned long long)st.bytes, (unsigned long long)c.bytes);
    printf("  %-14s leaves=%-6llu tables=%-5zu subs=%-5zu deeper=%-3zu entries=%-7zu depth=%u | builds=%llu relays=%llu refits=%llu deepened=%llu%s\n",
           phase, (unsigned long long)h->leaves, c.tables, c.subs, c.deeper, c.entries, c.depth, (unsigned long long)h->rebuilds,
           (unsigned long long)h->relays, (unsigned long long)h->refits, (unsigned long long)h->deepened,
           h->relay.kind ? " (relay running)" : "");
    return c;
}

static void gets(sp_t *t, uint64_t *s, uint64_t lo, uint64_t span, size_t n)
{
    for (size_t i = 0; i < n; i++) sp_get_u64(t, (uint64_t)(lo + rnd(s) % span), NULL);
}

/* byte keys in records: one length byte, then the bytes */
typedef struct { uint8_t len, b[40]; } lrec_t;
static sp_key_ref lrec_key(uint64_t val, void *ctx)
{
    (void)ctx;
    const lrec_t *r = (const lrec_t *)(uintptr_t)val;
    return (sp_key_ref){r->b, r->len};
}

/*
 * Keys that share a long prefix: the lens projects past it (zloc/tab.h, "Lens"), else every key would have
 * the same projection. Then keys below and above the prefix arrive: zloc must notice and fit the whole
 * tree again without one. Every lookup must find its key throughout.
 */
static void test_lens(uint64_t *s)
{
    enum { N = 100000, M = 20000, P = 24 };
    static const char pfx[P + 1] = "signpost/zloc/lens/test/";
    lrec_t *rec = calloc(N + 2 * M, sizeof *rec);
    sp_t *t = sp_new(lrec_key, NULL);
    hint_zloc_t *h = &t->hint;
    size_t n = 0, missed = 0;
    for (; n < N; n++) {
        lrec_t *r = &rec[n];
        r->len = P + 16;
        memcpy(r->b, pfx, P);
        for (int j = P; j < r->len; j++) r->b[j] = (uint8_t)(1 + rnd(s) % 255);
        sp_put(t, r->b, r->len, (uint64_t)(uintptr_t)r, NULL);
    }
    for (size_t i = 0; i < 4 * N; i++) {
        const lrec_t *r = &rec[rnd(s) % n];
        uint64_t v;
        missed += !(sp_get(t, r->b, r->len, &v) == 1 && v == (uint64_t)(uintptr_t)r);
    }
    CHECK(h->top && h->top->lens_off == P - SP_ZLOC_LENS_ROOM, "lens: offset %u for keys sharing %d bytes", h->top ? h->top->lens_off : 0, P);
    check_model(t, LIVE, 1, "lens");

    for (size_t i = 0; i < 2 * M; i++, n++) {               /* keys below and above the prefix */
        lrec_t *r = &rec[n];
        r->len = 20;
        r->b[0] = i % 2 ? 'a' : 'z';
        for (int j = 1; j < r->len; j++) r->b[j] = (uint8_t)(1 + rnd(s) % 255);
        sp_put(t, r->b, r->len, (uint64_t)(uintptr_t)r, NULL);
        const lrec_t *q = &rec[N + rnd(s) % (i + 1)];
        uint64_t v;
        missed += !(sp_get(t, q->b, q->len, &v) == 1 && v == (uint64_t)(uintptr_t)q);
    }
    for (size_t i = 0; i < 4 * N; i++) {
        const lrec_t *r = &rec[rnd(s) % n];
        uint64_t v;
        missed += !(sp_get(t, r->b, r->len, &v) == 1 && v == (uint64_t)(uintptr_t)r);
    }
    CHECK(missed == 0, "lens: %zu lookups missed", missed);
    CHECK(h->top && h->top->lens_off == 0, "lens: offset still %u with keys outside the prefix", h->top ? h->top->lens_off : 0);
    check_model(t, LIVE, 1, "lens outside");
    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    free(rec);
}

/*
 * Keys that share prefixes of their own (URLs: a host, then its paths): 16 hosts, the keys of each sharing 23
 * bytes, the whole set only its first byte. The tree's lens cannot help (one projection for a whole host),
 * so the buckets that its gets keep failing in get tables with deeper lenses (zloc/tab.h "Deeper lenses").
 */
static void test_deeper(uint64_t *s)
{
    enum { N = 100000, H = 16, P = 23 };
    lrec_t *rec = calloc(N, sizeof *rec);
    sp_t *t = sp_new(lrec_key, NULL);
    size_t missed = 0;
    for (size_t n = 0; n < N; n++) {
        lrec_t *r = &rec[n];
        unsigned host = (unsigned)(rnd(s) % H);
        snprintf((char *)r->b, sizeof r->b, "h%02u.example.org/path/", host * 6 + 3);   /* 23 bytes */
        r->len = P + 12;
        for (int j = P; j < r->len; j++) r->b[j] = (uint8_t)(1 + rnd(s) % 255);
        sp_put(t, r->b, r->len, (uint64_t)(uintptr_t)r, NULL);
    }
    for (size_t i = 0; i < 8 * N; i++) {
        const lrec_t *r = &rec[rnd(s) % N];
        uint64_t v;
        missed += !(sp_get(t, r->b, r->len, &v) == 1 && v == (uint64_t)(uintptr_t)r);
    }
    CHECK(missed == 0, "deeper: %zu lookups missed", missed);
    census_t c = check_model(t, LIVE, 1, "deeper lenses");
    CHECK(c.deeper > 0, "deeper: no table with a lens of its own");
    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    free(rec);
}

/*
 * The events alone keep every entry a valid start: a fit, then inserts with relays and repairs frozen,
 * so that what the splits and the shifts (a leaf giving entries to a neighbour, both ways) did to the
 * tables is all there is to check.
 */
static void test_events(uint64_t *s)
{
    sp_t *t = sp_new(NULL, NULL);
    hint_zloc_t *h = &t->hint;
    for (size_t i = 0; i < 200000; i++) sp_put_u64(t, (uint64_t)(1 + rnd(s) % (1ull << 40)), i);
    CHECK(hint_zloc_build(h, t) == 0, "events: the fit failed");
    check_model(t, STARTS, 1, "fitted");
    SP_WR(h->frozen, 1);
    size_t shifted = t->shifted;
    for (size_t i = 0; i < 200000; i++) sp_put_u64(t, (uint64_t)(1 + rnd(s) % (1ull << 40)), i);
    CHECK(t->shifted > shifted, "events: no leaf gave entries to a neighbour");
    check_model(t, STARTS, 1, "events alone");
    sp_free(t);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);                      /* failures (stderr) in order with the phases */
    printf("SP_HINT=zloc SP_ZLOC_MIN_LEAVES=%d BPL=%d T=%d RELAY_STEP=%d RELAY_EVERY=%d\n", SP_ZLOC_MIN_LEAVES, SP_ZLOC_BPL,
           SP_ZLOC_T, SP_ZLOC_RELAY_STEP, SP_ZLOC_RELAY_EVERY);
    uint64_t s = 0xBADC0DE;
    sp_t *t = sp_new(NULL, NULL);
    hint_zloc_t *h = &t->hint;

    /* uniform growth by 64x: the top table is halved again and again */
    for (size_t i = 0; i < 400000; i++) {
        sp_put_u64(t, (uint64_t)(1 + rnd(&s) % (1ull << 40)), i);
        if (i % 4 == 0) gets(t, &s, 1, 1ull << 40, 1);
    }
    gets(t, &s, 1, 1ull << 40, 400000);
    uint64_t r0 = h->relays;
    check_model(t, LIVE, 1, "grown");
    CHECK(h->rebuilds == 1, "built %llu times: only the seed may build", (unsigned long long)h->rebuilds);
    CHECK(r0 >= 3, "only %llu relays while the tree grew 64x", (unsigned long long)r0);

    /* clusters that grow inside the top buckets: sub-tables, cut when the top table is halved, and halved themselves */
    for (size_t i = 0; i < 300000; i++) {
        uint64_t c = rnd(&s) % 8;
        sp_put_u64(t, (uint64_t)((c + 1) * (1ull << 37) + rnd(&s) % (1ull << 22)), i);
        if (i % 2 == 0) gets(t, &s, (c + 1) * (1ull << 37), 1ull << 22, 1);
    }
    for (size_t i = 0; i < 400000; i++) { uint64_t c = rnd(&s) % 8; gets(t, &s, (c + 1) * (1ull << 37), 1ull << 22, 1); }
    check_model(t, LIVE, 1, "clusters");

    /* appends far above the top table: it is extended by relay, and the clusters below keep their sub-tables */
    size_t subs_before = check_model(t, LIVE, 1, "before append").subs;
    uint64_t k = 1ull << 44;
    for (size_t i = 0; i < 200000; i++) {
        sp_put_u64(t, (uint64_t)(k += 1 + rnd(&s) % 1000), i);
        if (i % 2 == 0) sp_get_u64(t, (uint64_t)(k - rnd(&s) % 100000), NULL);
    }
    gets(t, &s, 1ull << 44, k - (1ull << 44), 200000);
    CHECK(check_model(t, LIVE, 0, "appended").subs >= subs_before, "appended: sub-tables of live keys were dropped");
    CHECK(h->rebuilds == 1, "built %llu times: only the seed may build", (unsigned long long)h->rebuilds);

    /* deletes free leaves: entries may name dead or recycled nodes (allowed, a hint) but never start above their keys */
    for (size_t i = 0; i < 300000; i++) sp_del_u64(t, (uint64_t)(1 + rnd(&s) % (1ull << 44)));
    gets(t, &s, 1, 1ull << 44, 200000);
    check_model(t, ANY, 0, "after deletes");

    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);

    /* a window that slides up through an empty key space: the buckets it leaves behind are dropped by relay */
    t = sp_new(NULL, NULL);
    h = &t->hint;
    enum { W = 20000 };
    static uint64_t ring[W];
    uint64_t hi = 1;
    for (size_t i = 0; i < 2000000; i++) {
        if (i >= W) sp_del_u64(t, (uint64_t)ring[i % W]);      /* the oldest key leaves the window */
        sp_put_u64(t, (uint64_t)hi, i);
        ring[i % W] = hi;
        hi += 1 + rnd(&s) % 4096;
        if (i % 2 == 0) sp_get_u64(t, (uint64_t)ring[rnd(&s) % (i < W ? i + 1 : W)], NULL);
    }
    census_t c = check_model(t, ANY, 0, "window");
    {
        hint_node_t n0;
        node_t *first = sp_node_cover(t, KK(h->top->base), 0);
        int ok = first && sp_node_read(t, first, &n0);
        printf("  window: top base=%llx shift=%u nb=%llu | first leaf ok=%d lo=%llx hi=%llx | keys %llx..%llx\n",
               (unsigned long long)h->top->base, h->top->shift, (unsigned long long)h->top->nbuckets, ok,
               ok ? (unsigned long long)sp_key_proj(n0.lo) : 0ull, ok ? (unsigned long long)sp_key_proj(n0.hi) : 0ull,
               (unsigned long long)ring[0], (unsigned long long)hi);
    }
    CHECK(c.entries < 64 * (size_t)h->leaves + 4096, "window: %zu entries for %llu leaves (the empty buckets were not dropped)",
          c.entries, (unsigned long long)h->leaves);
    CHECK(h->rebuilds == 1, "window: built %llu times: only the seed may build", (unsigned long long)h->rebuilds);
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);

    test_lens(&s);
    test_deeper(&s);
    test_events(&s);
    return TEST_DONE();
}
#else
int main(void)
{
    printf("SP_HINT is not zloc: nothing to check\n");
    return TEST_DONE();
}
#endif
