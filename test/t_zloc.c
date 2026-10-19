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

typedef struct { size_t tables, entries, named, subs, segs, slots; uint64_t bytes; unsigned depth; } census_t;

static size_t tbytes(uint64_t nb, unsigned depth)          /* a top table carries its lens */
{
    return (sizeof(zloc_tab_t) + nb * sizeof(uint64_t) + (depth ? 0 : sizeof(zloc_lens_t)) + SP_CACHE_LINE - 1) & ~(size_t)(SP_CACHE_LINE - 1);
}

static const zloc_tab_t *g_top;                             /* the hierarchy being checked: its lens projects */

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
    CHECK(claim < STARTS || zloc_proj(g_top, nn.lo) <= kp, "%s at %llx: names a node that starts at %llx, above %llx", what,
          (unsigned long long)at, (unsigned long long)zloc_proj(g_top, nn.lo), (unsigned long long)kp);
    return 1;
}

static sp_key_t seg_route(const zloc_seg_t *seg, uint64_t slot)
{
    return sp_key_from_bytes(seg->arena + seg->key_off[slot], seg->key_len[slot]);
}

/*
 * A segment serving keys from `first` (projected) on: route keys strictly increasing over the bottom slots, the
 * first one projecting at or below `first`; every head the route key's bytes from its node's prefix; every
 * slot's leaf (as far as `claim` goes) starting at or below its route key, which is what makes it a valid start.
 */
static void check_seg(sp_t *t, const zloc_seg_t *seg, uint64_t first, int claim, census_t *c)
{
    c->segs++;
    c->bytes += seg->bytes;
    CHECK(!(seg->version & 1) && !seg->lock, "segment at %llx: left locked", (unsigned long long)first);
    CHECK(seg->levels >= 1 && seg->levels <= ZLOC_SEG_LEVELS && seg->nodes[seg->levels - 1] == 1, "segment at %llx: %u levels",
          (unsigned long long)first, seg->levels);
    sp_key_t prev = SP_KEY_MIN;
    for (uint32_t j = 0; j < seg->nodes[0]; j++) {
        uint32_t node = seg->first_node[0] + j, used = seg->count[j];
        CHECK(used >= 1 && used <= ZLOC_SEG_F, "segment at %llx: bottom node %u holds %u", (unsigned long long)first, j, used);
        for (uint32_t i = 0; i < used; i++) {
            uint64_t slot = (uint64_t)j * ZLOC_SEG_F + i;
            sp_key_t r = seg_route(seg, slot);
            if (slot) CHECK(sp_key_lt(prev, r), "segment at %llx: route keys out of order at slot %llu", (unsigned long long)first, (unsigned long long)slot);
            else      CHECK(zloc_proj(g_top, r) <= first, "segment at %llx: its first route key is above it", (unsigned long long)first);
            CHECK(seg->heads[node][i] == sp_key_head(r, seg->pfx[node]), "segment at %llx: slot %llu's head", (unsigned long long)first,
                  (unsigned long long)slot);
            prev = r;
            c->slots++;
            node_t *n = node_from_index(seg->leaf[slot]);
            hint_node_t nn;
            int ok = n && sp_node_read(t, n, &nn);
            CHECK(ok || claim == ANY, "segment at %llx: slot %llu names a node that is not live", (unsigned long long)first, (unsigned long long)slot);
            if (!ok || claim == ANY) continue;
            c->named++;
            CHECK(nn.level == 0, "segment at %llx: slot %llu names a node above the leaves", (unsigned long long)first, (unsigned long long)slot);
            CHECK(claim < STARTS || sp_key_le(nn.lo, r), "segment at %llx: slot %llu names a leaf that starts above its route key",
                  (unsigned long long)first, (unsigned long long)slot);
        }
    }
    for (unsigned k = 1; k < seg->levels; k++)              /* an upper entry: its child's first route key */
        for (uint32_t j = 0; j < seg->nodes[k]; j++)
            for (uint32_t i = 0; i < ZLOC_SEG_F && (uint64_t)j * ZLOC_SEG_F + i < seg->nodes[k - 1]; i++) {
                uint64_t e = (uint64_t)j * ZLOC_SEG_F + i, node = seg->first_node[k] + j;
                CHECK(seg->heads[node][i] == sp_key_head(seg_route(seg, (e << (4 * (k - 1))) * ZLOC_SEG_F), seg->pfx[node]),
                      "segment at %llx: level %u entry %llu's head", (unsigned long long)first, k, (unsigned long long)e);
            }
}

/* a table serving the keys [lo, hi) of its parent (the top table: its own range) */
static void check_tab(sp_t *t, const zloc_tab_t *tab, uint64_t lo, uint64_t hi, unsigned depth, int top, int claim, census_t *c)
{
    c->tables++;
    c->bytes += tbytes(tab->nbuckets, tab->depth);
    if (depth > c->depth) c->depth = depth;
    CHECK(tab->nbuckets > 0, "table without buckets");
    if (!top) {
        CHECK(tab->base >= lo || tab->base + (tab->nbuckets << tab->shift) > lo, "sub-table at %llx lies below its bucket [%llx, %llx)",
              (unsigned long long)tab->base, (unsigned long long)lo, (unsigned long long)hi);
        CHECK(tab->base < hi, "sub-table at %llx starts past its bucket [%llx, %llx)", (unsigned long long)tab->base,
              (unsigned long long)lo, (unsigned long long)hi);
        CHECK(!hent_is_sub(tab->below), "below entry is a pointer");
        c->named += starts_below(t, hent_leaf(tab->below), tab->base > lo ? lo : tab->base, claim, "below", tab->base);
    }
    for (uint64_t b = 0; b < tab->nbuckets; b++) {
        uint64_t s = tab->base + (b << tab->shift), e = tab->entry[b];
        uint64_t end = s + ((uint64_t)1 << tab->shift);
        c->entries++;
        if (hent_is_seg(e)) {
            check_seg(t, hent_sub_ptr(e), s > lo ? s : lo, claim, c);
            continue;
        }
        if (hent_is_sub(e)) {
            c->subs++;
            /* keys of this bucket that reach it: [max(s, lo), min(end, hi)), or past its range up to hi for the last one */
            uint64_t klo = s > lo ? s : lo, khi = b == tab->nbuckets - 1 && !top ? hi : (end < hi ? end : hi);
            check_tab(t, hent_sub_ptr(e), klo, khi, depth + 1, 0, claim, c);
            continue;
        }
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
    g_top = top;
    check_tab(t, top, top->base, top->base + (top->nbuckets << top->shift), 0, 1, claim, &c);
    if (dense) CHECK(c.named > c.entries / 4, "%s: the tables name almost nothing (%zu of %zu entries)", phase, c.named, c.entries);
    hint_stats_t st;
    hint_zloc_stats(h, &st);
    CHECK(c.bytes == st.bytes, "%s: %llu bytes reported, %llu in the tables", phase,
          (unsigned long long)st.bytes, (unsigned long long)c.bytes);
    printf("  %-14s leaves=%-6llu tables=%-5zu subs=%-5zu segs=%-4zu entries=%-7zu depth=%u | builds=%llu relays=%llu refits=%llu deepened=%llu%s\n",
           phase, (unsigned long long)h->leaves, c.tables, c.subs, c.segs, c.entries, c.depth, (unsigned long long)h->rebuilds,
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
 * Keys whose leaves the projection cannot tell apart: many sites, the pages of each sharing the 8 bytes past the
 * lens' offset ("site0042"), so a site's leaves all start at one projection. Their buckets must become segments,
 * every lookup find its key, and every slot name a leaf at or below its route key; then more pages arrive (the
 * segments go stale: still valid starts).
 */
static void test_segments(uint64_t *s)
{
    enum { SITES = 300, PAGES = 800, N = SITES * PAGES };
    lrec_t *rec = calloc(2 * N, sizeof *rec);
    sp_t *t = sp_new(lrec_key, NULL);
    hint_zloc_t *h = &t->hint;
    size_t n = 0, missed = 0;
    for (size_t i = 0; i < 2 * N; i++) {                    /* sites in random order, pages in random order */
        lrec_t *r = &rec[i];
        unsigned site = (unsigned)(rnd(s) % SITES), page = (unsigned)(rnd(s) % 100000000);
        r->len = (uint8_t)snprintf((char *)r->b, sizeof r->b, "https://www.site%04u/p/%08u", site, page);
    }
    for (; n < N; n++) sp_put(t, rec[n].b, rec[n].len, (uint64_t)(uintptr_t)&rec[n], NULL);
    for (size_t i = 0; i < 8 * N; i++) {
        const lrec_t *r = &rec[rnd(s) % n];
        uint64_t v;
        missed += !(sp_get(t, r->b, r->len, &v) == 1 && ((const lrec_t *)(uintptr_t)v)->len == r->len &&
                    !memcmp(((const lrec_t *)(uintptr_t)v)->b, r->b, r->len));
    }
    census_t c = check_model(t, LIVE, 1, "segments");
    CHECK(c.segs > 0 && h->segments > 0, "segments: none made for leaves that share their starts");
    CHECK(c.slots > (size_t)h->leaves / 2, "segments: %zu slots for %llu leaves", c.slots, (unsigned long long)h->leaves);
    SP_WR(h->frozen, 1);                                    /* splits inside them, the events alone: every slot still a valid start */
    for (; n < 3 * N / 2; n++) sp_put(t, rec[n].b, rec[n].len, (uint64_t)(uintptr_t)&rec[n], NULL);
    check_model(t, STARTS, 1, "segment events");
    SP_WR(h->frozen, 0);
    uint64_t refitted = h->segments;
    for (; n < 2 * N; n++) {                                /* with feedback: stale segments are fitted again */
        sp_put(t, rec[n].b, rec[n].len, (uint64_t)(uintptr_t)&rec[n], NULL);
        sp_get(t, rec[rnd(s) % n].b, rec[rnd(s) % n].len, NULL);
    }
    for (size_t i = 0; i < 4 * N; i++) {
        const lrec_t *r = &rec[rnd(s) % n];
        uint64_t v;
        missed += !(sp_get(t, r->b, r->len, &v) == 1 && ((const lrec_t *)(uintptr_t)v)->len == r->len &&
                    !memcmp(((const lrec_t *)(uintptr_t)v)->b, r->b, r->len));
    }
    CHECK(missed == 0, "segments: %zu lookups missed", missed);
    CHECK(h->segments > refitted, "segments: none fitted again after %zu more keys", (size_t)N);
    check_model(t, LIVE, 1, "segments grown");
    for (size_t i = 0; i < N; i++) {                        /* deletes: unlinked leaves, their slots redirected */
        const lrec_t *r = &rec[rnd(s) % n];
        sp_del(t, r->b, r->len, NULL);
        sp_get(t, rec[rnd(s) % n].b, rec[rnd(s) % n].len, NULL);
    }
    check_model(t, ANY, 0, "segment deletes");
    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    free(rec);
}

/*
 * Segments under threads: every thread inserts its share of a few sites' pages (the splits land in the same
 * segments at once, so their try-locks and seqlocks are contended) and looks up what it inserted, and what the
 * others did, while segments are fitted again. Every lookup of a key known inserted must find it (the tsan
 * build checks the races).
 */
enum { CS_THREADS = 4, CS_SITES = 40, CS_PER = 30000 };
typedef struct { sp_t *t; lrec_t *rec; size_t done[CS_THREADS]; } cseg_t;

static void cseg_run(void *arg, int idx)
{
    cseg_t  *c = arg;
    uint64_t s = 0x5EED + (uint64_t)idx;
    for (size_t i = 0; i < CS_PER; i++) {
        lrec_t *r = &c->rec[(size_t)idx * CS_PER + i];
        sp_put(c->t, r->b, r->len, (uint64_t)(uintptr_t)r, NULL);
        __atomic_store_n(&c->done[idx], i + 1, __ATOMIC_RELEASE);
        const lrec_t *q = &c->rec[(size_t)idx * CS_PER + rnd(&s) % (i + 1)];   /* one of its own: inserted */
        uint64_t v;
        CHECK(sp_get(c->t, q->b, q->len, &v) == 1, "segments, threads: an inserted key was not found");
        int other = (int)(rnd(&s) % CS_THREADS);
        size_t upto = __atomic_load_n(&c->done[other], __ATOMIC_ACQUIRE);
        if (upto) {
            q = &c->rec[(size_t)other * CS_PER + rnd(&s) % upto];
            CHECK(sp_get(c->t, q->b, q->len, &v) == 1, "segments, threads: another thread's key was not found");
        }
    }
}

static void test_segments_threads(uint64_t *s)
{
    cseg_t c = {.t = sp_new(lrec_key, NULL), .rec = calloc((size_t)CS_THREADS * CS_PER, sizeof(lrec_t))};
    for (size_t i = 0; i < (size_t)CS_THREADS * CS_PER; i++) {   /* distinct keys: page numbers by index */
        lrec_t *r = &c.rec[i];
        r->len = (uint8_t)snprintf((char *)r->b, sizeof r->b, "https://www.site%04u/p/%08zu", (unsigned)(rnd(s) % CS_SITES), i);
    }
    test_parallel(CS_THREADS, cseg_run, &c);
    census_t census = check_model(c.t, LIVE, 1, "segment threads");
    CHECK(census.segs > 0, "segments, threads: none made");
    char err[200];
    CHECK(sp_check(c.t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(c.t);
    free(c.rec);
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
    test_segments(&s);
    test_segments_threads(&s);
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
