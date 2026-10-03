/*
 * The prefix model (hint/models/pfx/). Only meaningful when the tree uses it
 * (SP_HINT=SP_HINT_PFX); other builds just say so.
 *
 * What the lemma cannot show: wrong entries never change results, so a bug in
 * how pfx inherits or learns entries would only cost speed and stay invisible.
 * On a quiescent tree, this checks that every entry names a live node of this
 * tree whose lo is at or below every key the entry can send to it, and that the
 * model actually learned (coarse entries, fine admissions, landings that hit).
 */
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "test.h"

#if SP_HINT == SP_HINT_PFX
static uint64_t rnd(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

/* entry e for the range [s, s + 2^w): both of its nodes are live, of this tree and not above the keys they get */
static size_t check_entry(sp_t *t, uint64_t s, unsigned w, uint64_t e, const char *what, int strict)
{
    size_t live = 0;
    hint_node_t nn;
    node_t *leaf = node_from_index(hent_e_leaf(e)), *next = node_from_index(hent_e_next(e));
    if (leaf) {
        int ok = sp_node_read(t, leaf, &nn);
        CHECK(ok || !strict, "%s at %llx: names a node that is not live", what, (unsigned long long)s);
        if (ok) { live++; CHECK(sp_key_proj(nn.lo) <= s, "%s at %llx: leaf field starts above the range", what, (unsigned long long)s); }
    }
    if (next) {
        int ok = sp_node_read(t, next, &nn);
        CHECK(ok || !strict, "%s at %llx: next field names a node that is not live", what, (unsigned long long)s);
        uint64_t first = s + (hent_e_q(e) << hent_qshift(w));      /* the smallest key the entry sends to `next` */
        if (ok) { live++; CHECK(sp_key_proj(nn.lo) <= first, "%s at %llx: next field starts above its keys", what, (unsigned long long)s); }
    }
    return live;
}

static void check_model(sp_t *t, int strict_fine, const char *phase)
{
    hint_pfx_t *h = &t->hint;
    pfx_coarse_t *c = h->coarse;
    pfx_fine_t *f = h->fine;
    CHECK(c && f, "%s: no tables", phase);
    if (!c || !f) return;
    size_t coarse = 0, fine = 0, crowded = 0, widths = 0;
    for (uint64_t b = 0; b < c->nb; b++) {
        coarse += check_entry(t, c->base + (b << c->shift), c->shift, c->e[b], "coarse", 1);  /* nodes above the leaves never die */
        crowded += (c->fs[b] & PFX_CROWDED) != 0;
        widths  += (c->fs[b] & PFX_FS_MASK) != 0;
    }
    for (uint64_t k = 0; k < (f->mask + 1) * PFX_WAYS; k++) {
        uint64_t tag = f->w[k].tag;
        if (!tag) continue;
        unsigned w = tag & PFX_FS_MASK;
        CHECK(w >= PFX_FS_MIN, "fine tag with width %u", w);
        fine += check_entry(t, tag & ~(uint64_t)PFX_FS_MASK, w, f->w[k].e, "fine", strict_fine);
    }
    printf("  %s: buckets=%llu named=%zu crowded=%zu with-prefixes=%zu | fine sets=%llu live=%zu | grids=%llu admits=%llu repairs=%llu\n",
           phase, (unsigned long long)c->nb, coarse, crowded, widths, (unsigned long long)(f->mask + 1), fine,
           (unsigned long long)h->grids, (unsigned long long)h->admits, (unsigned long long)h->repairs);
    CHECK(coarse > c->nb / 4, "%s: the coarse array learned almost nothing", phase);
    CHECK(fine > 0 && h->admits > 0, "%s: no fine entries were admitted", phase);
}

/*
 * Even keys: no bucket is crowded, and the prefixes are about one leaf wide (shift - fs = log2 LPB), also
 * after the grid has been redone as the tree grew. Both switches are one-way, so firing them on entries that
 * are merely stale (the tree split since) would be a silent loss; this catches it. Fine entries must also
 * spread over the table (a weak hash once put every prefix of a width into one set).
 */
static void check_even(void)
{
    uint64_t s = 7;
    sp_t *t = sp_new(NULL, NULL);
    for (size_t i = 0; i < 200000; i++) sp_put_u64(t, (uint64_t)(1 + rnd(&s) % ((uint64_t)1 << 40)), i);
    for (size_t i = 0; i < 400000; i++) sp_get_u64(t, (uint64_t)(1 + rnd(&s) % ((uint64_t)1 << 40)), NULL);
    hint_pfx_t *h = &t->hint;
    pfx_coarse_t *c = h->coarse;
    pfx_fine_t *f = h->fine;
    size_t crowded = 0, with = 0, right = 0, used = 0;
    unsigned want = 0;
    while (((unsigned)1 << want) < SP_PFX_LPB) want++;
    for (uint64_t b = 0; b < c->nb; b++) {
        unsigned fs = c->fs[b] & PFX_FS_MASK;
        crowded += (c->fs[b] & PFX_CROWDED) != 0;
        if (fs) { with++; right += c->shift - fs == want || fs == PFX_FS_MIN; }
    }
    for (uint64_t k = 0; k < (f->mask + 1) * PFX_WAYS; k++) used += f->w[k].tag != 0;
    printf("  even keys: buckets=%llu crowded=%zu with-prefixes=%zu of-the-right-width=%zu | fine ways used %zu of %llu\n",
           (unsigned long long)c->nb, crowded, with, right, used, (unsigned long long)(f->mask + 1) * PFX_WAYS);
    CHECK(crowded <= c->nb / 20, "even keys: %zu of %llu buckets marked crowded", crowded, (unsigned long long)c->nb);
    CHECK(right >= with * 9 / 10, "even keys: %zu of %zu buckets have prefixes of the wrong width", with - right, with);
    CHECK(used >= (f->mask + 1) * PFX_WAYS / 2, "even keys: only %zu fine ways used: are the prefixes spread over the sets?", used);
    sp_free(t);
}

int main(void)
{
    printf("SP_HINT=pfx SP_PFX_MIN_LEAVES=%d LPB=%d LPS=%d\n", SP_PFX_MIN_LEAVES, SP_PFX_LPB, SP_PFX_LPS);
    uint64_t s = 0xBADC0DE;
    enum { N = 200000 };
    sp_t *t = sp_new(NULL, NULL);

    /* growth without deletes: no node is ever freed, so every entry must be exact */
    for (size_t i = 0; i < N; i++) sp_put_u64(t, (uint64_t)(1 + rnd(&s) % (1u << 30)), i);
    for (size_t i = 0; i < 4 * N; i++) sp_get_u64(t, (uint64_t)(1 + rnd(&s) % (1u << 30)), NULL);
    /* a dense clump in a corner: crowded buckets, narrow prefixes */
    for (size_t i = 0; i < N / 2; i++) sp_put_u64(t, (uint64_t)((1u << 30) + 1000 + i), i);
    for (size_t i = 0; i < 2 * N; i++) sp_get_u64(t, (uint64_t)((1u << 30) + 1000 + rnd(&s) % (N / 2)), NULL);
    check_model(t, 1, "grown");

    /* deletes free leaves: fine entries may name dead or recycled nodes (allowed, a hint), coarse ones may not */
    for (size_t i = 0; i < N / 2; i++) sp_del_u64(t, (uint64_t)((1u << 30) + 1000 + i));
    for (size_t i = 0; i < 2 * N; i++) sp_get_u64(t, (uint64_t)(1 + rnd(&s) % (1u << 30)), NULL);
    check_model(t, 0, "after deletes");

    char err[200];
    CHECK(sp_check(t, NULL, err, sizeof err) == 0, "%s", err);
    sp_free(t);
    check_even();
    ebr_quiesce();
    return TEST_DONE();
}
#else
int main(void)
{
    printf("SP_HINT is not pfx: nothing to check\n");
    return TEST_DONE();
}
#endif
