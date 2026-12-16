/* L2: node layout and exact in-node operations, checked against a plain sorted-array model */
#include <stdlib.h>
#include <string.h>
#include "node/node.h"
#include "test.h"

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)   /* xorshift64 */
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static node_t *new_node(unsigned level, uint64_t lo, uint64_t hi)
{
    node_t *n = aligned_alloc(SP_CACHE_LINE, SP_NODE_SIZE);
    memset(n, 0, SP_NODE_SIZE);
    node_init(n, level, KK(lo), KK(hi));
    return n;
}

static void test_layout(void)
{
    node_t *n = new_node(0, 0, UINT64_MAX);
    printf("SP_NODE_SIZE=%d header=%zu SP_CAP=%zu SP_MAX_HEIGHT=%d\n",
           SP_NODE_SIZE, offsetof(node_t, body), (size_t)SP_CAP, (int)SP_MAX_HEIGHT);

    /* tags, heads and values (a leaf, each head width), keys and children (internal) must not overlap and
       must stay inside the node */
    char *base = (char *)n, *end = base + SP_NODE_SIZE;
    static const unsigned ws[2] = {8, SP_REC_W};
    for (int i = 0; i < 2; i++) {
        unsigned w = ws[i], cap = (unsigned)SP_LEAF_CAP(w);
        CHECK((char *)node_tags(n, w) + cap <= (char *)node_heads_w(n, w), "w=%u: tags reach the heads", w);
        CHECK((char *)node_heads_w(n, w) + cap * w <= (char *)node_vals_w(n, w), "w=%u: heads reach the values", w);
        CHECK((char *)node_vals_w(n, w) - ((char *)node_heads_w(n, w) + cap * w) < 8, "w=%u: padding < 8", w);
        CHECK((char *)(node_vals_w(n, w) + cap) <= end, "w=%u: values leave the node", w);
        CHECK(((uintptr_t)node_heads_w(n, w) & 7) == 0 && ((uintptr_t)node_vals_w(n, w) & 7) == 0, "w=%u: alignment", w);
    }
    printf("SP_CAP_REC=%zu (heads of %d bytes)\n", (size_t)SP_CAP_REC, (int)SP_REC_W);
    CHECK((char *)node_ikeys(n) + SP_ICAP * sizeof(sp_key_t) <= (char *)node_kids(n));
    CHECK((char *)(node_kids(n) + SP_ICAP) <= end);
    CHECK(((uintptr_t)node_vals(n, NULL) & 7) == 0 && ((uintptr_t)node_kids(n) & 7) == 0);

    /* writing the last slot must not disturb the last head or the header */
    node_heads(n)[SP_CAP - 1]  = 0x1111;
    node_slots(n, NULL)[SP_CAP - 1].val = 0x2222;
    CHECK(node_heads(n)[SP_CAP - 1] == 0x1111 && node_slots(n, NULL)[SP_CAP - 1].val == 0x2222);
    CHECK(KU(n->lo) == 0 && KU(n->hi) == UINT64_MAX && n->num == 0);
    CHECK(node_covers(n, KK(1)) && node_covers(n, KK(UINT64_MAX - 1)) && !node_covers(n, KK(UINT64_MAX)));
    free(n);
}

/* model: sorted array of distinct keys */
typedef struct {
    uint64_t k[SP_CAP]; uint64_t v[SP_CAP];
    uint32_t n;
} model_t;

static uint32_t model_lb(const model_t *m, uint64_t key)
{
    uint32_t i = 0;
    while (i < m->n && m->k[i] < key) i++;
    return i;
}

static void model_insert(model_t *m, uint64_t key, uint64_t val)
{
    uint32_t p = model_lb(m, key);
    memmove(m->k + p + 1, m->k + p, (m->n - p) * sizeof(uint64_t));
    memmove(m->v + p + 1, m->v + p, (m->n - p) * sizeof(uint64_t));
    m->k[p] = key; m->v[p] = val; m->n++;
}

static void expect_same(node_t *n, const model_t *m, const char *what)
{
    CHECK(n->num == m->n, "%s: num %u vs %u", what, n->num, m->n);
    for (uint32_t i = 0; i < m->n && i < n->num; i++) {
        CHECK(node_heads(n)[i] == m->k[i] && node_slots(n, NULL)[i].val == m->v[i], "%s: entry %u", what, i);
        CHECK(((const uint8_t *)node_tags(n, 8))[i] == sp_tag(KK(m->k[i])), "%s: tag %u", what, i);
    }
}

/* all probe keys around every stored key, plus the extremes */
static void check_searches(node_t *n, const model_t *m)
{
    uint64_t probes[3 * SP_CAP + 4];
    size_t np = 0;
    probes[np++] = 1; probes[np++] = 2; probes[np++] = UINT64_MAX - 1; probes[np++] = UINT64_MAX - 2;
    for (uint32_t i = 0; i < m->n; i++) {
        probes[np++] = m->k[i] - 1; probes[np++] = m->k[i]; probes[np++] = m->k[i] + 1;
    }
    for (size_t i = 0; i < np; i++) {
        uint64_t key = probes[i];
        uint32_t want = model_lb(m, key);
        uint32_t got  = node_leaf_lower_bound(n, KK(key), NULL);
        CHECK(got == want, "lower_bound(%lu): %u vs %u (num=%u)", (unsigned long)key, got, want, m->n);

        /* find: the key's position if stored, else num; and every tag matches its key */
        uint32_t f = want < m->n && m->k[want] == key ? want : m->n;
        CHECK(node_leaf_find_opt(n, vl_load(&n->ctrl), n->num, KK(key), NULL) == f, "find(%lu): %u vs %u (num=%u)", (unsigned long)key, node_leaf_find_opt(n, vl_load(&n->ctrl), n->num, KK(key), NULL), f, m->n);
    }
}

static void test_search_and_insert(void)
{
    /* many random fills, every size 0..SP_CAP, with checks at every size */
    for (int round = 0; round < 40; round++) {
        node_t *n = new_node(0, 0, UINT64_MAX);
        model_t *m = calloc(1, sizeof *m);
        check_searches(n, m);                                   /* empty node */
        while (m->n < SP_CAP) {
            /* small key space early on gives dense neighbours, wide space later */
            uint64_t key = 2 + rnd() % (round % 2 ? 100000 : 4 * SP_CAP);
            uint32_t p = node_leaf_lower_bound(n, KK(key), NULL);
            if (p < n->num && node_heads(n)[p] == key) continue;   /* leaf semantics: already present */
            uint64_t val = rnd();
            node_insert_at(n, p, KK(key), (slot_t){.val = val}, NULL);
            model_insert(m, key, val);
            if (m->n % 7 == 0 || m->n == SP_CAP) check_searches(n, m);
        }
        expect_same(n, m, "after fill");
        free(m); free(n);
    }
}

static void test_remove_and_split(void)
{
    node_t *n = new_node(0, 0, UINT64_MAX);
    model_t *m = calloc(1, sizeof *m);
    for (uint32_t i = 0; i < SP_CAP; i++) {
        node_insert_at(n, i, KK(10 * (i + 1)), (slot_t){.val = i}, NULL);
        model_insert(m, 10 * (i + 1), i);
    }
    /* remove from the front, middle, back */
    uint32_t order[] = {0, (uint32_t)SP_CAP / 2 - 1, (uint32_t)SP_CAP - 3};
    for (int i = 0; i < 3; i++) {
        uint32_t p = order[i];
        node_remove_at(n, p, NULL);
        memmove(m->k + p, m->k + p + 1, (m->n - p - 1) * sizeof(uint64_t));
        memmove(m->v + p, m->v + p + 1, (m->n - p - 1) * sizeof(uint64_t));
        m->n--;
        expect_same(n, m, "after remove");
    }
    check_searches(n, m);

    /* split at the median: every entry lands in exactly one half, in order */
    uint32_t mid = n->num / 2, total = n->num;
    node_t *r = new_node(0, m->k[mid], UINT64_MAX);
    node_move_tail(n, r, mid, NULL);
    CHECK(n->num == mid && r->num == total - mid);
    for (uint32_t i = 0; i < mid; i++)          CHECK(node_heads(n)[i] == m->k[i] && node_slots(n, NULL)[i].val == m->v[i]);
    for (uint32_t i = 0; i < r->num; i++)       CHECK(node_heads(r)[i] == m->k[mid + i] && node_slots(r, NULL)[i].val == m->v[mid + i]);
    CHECK(node_heads(r)[0] == KU(r->lo), "the right half's first key is its new fence");
    for (uint32_t i = 0; i < r->num; i++)       CHECK(node_leaf_find_opt(r, vl_load(&r->ctrl), r->num, KK(m->k[mid + i]), NULL) == i, "find in the right half");
    for (uint32_t i = 0; i < mid; i++)          CHECK(node_leaf_find_opt(n, vl_load(&n->ctrl), n->num, KK(m->k[i]), NULL) == i, "find in the left half");
    if (mid < total)                            CHECK(node_leaf_find_opt(n, vl_load(&n->ctrl), n->num, KK(m->k[mid]), NULL) == n->num, "a moved key is gone");

    /* moving nothing / everything */
    node_t *e = new_node(0, 0, UINT64_MAX);
    node_move_tail(r, e, r->num, NULL);
    CHECK(e->num == 0);
    node_move_tail(r, e, 0, NULL);
    CHECK(r->num == 0 && e->num == total - mid);
    for (uint32_t i = 0; i < e->num; i++)       CHECK(node_leaf_find_opt(e, vl_load(&e->ctrl), e->num, KK(m->k[mid + i]), NULL) == i, "find after moving all");
    free(m); free(n); free(r); free(e);
}

/* a leaf's tail (node.h): appends in any order, removals from both parts, settled at random moments */
static void test_tail(void)
{
    for (int round = 0; round < 200; round++) {
        node_t *n = new_node(0, 0, UINT64_MAX);
        model_t *m = calloc(1, sizeof *m);
        int ascending = round % 8 == 0;                         /* keys that arrive in order: no tail */
        uint64_t next = 10;
        while (m->n < SP_CAP) {
            uint64_t key = ascending ? (next += 1 + rnd() % 5) : 2 + rnd() % (round % 2 ? 100000 : 4 * SP_CAP);
            uint32_t at  = model_lb(m, key);
            if (at < m->n && m->k[at] == key) continue;
            CHECK(node_leaf_find_opt(n, vl_load(&n->ctrl), n->num, KK(key), NULL) == n->num, "an absent key is not found");
            uint64_t val = rnd();
            node_leaf_append(n, KK(key), val, NULL);
            model_insert(m, key, val);
            CHECK(n->sorted <= n->num && (!ascending || n->sorted == n->num), "sorted %u of %u", n->sorted, n->num);
            for (uint32_t i = 1; i < n->sorted; i++) CHECK(node_heads(n)[i - 1] < node_heads(n)[i], "the sorted entries are in order");
            if (rnd() % 16 == 0 && m->n > 1) {                  /* remove one, from wherever it is */
                uint32_t gone = (uint32_t)(rnd() % m->n);
                uint32_t pos  = node_leaf_find_opt(n, vl_load(&n->ctrl), n->num, KK(m->k[gone]), NULL);
                CHECK(pos < n->num && node_slots(n, NULL)[pos].val == m->v[gone], "a key of the model is found, with its value");
                node_remove_at(n, pos, NULL);
                memmove(m->k + gone, m->k + gone + 1, (m->n - gone - 1) * sizeof(uint64_t));
                memmove(m->v + gone, m->v + gone + 1, (m->n - gone - 1) * sizeof(uint64_t));
                m->n--;
            }
            if (rnd() % (round % 4 == 1 ? 3 : 40) == 0 || m->n == SP_CAP) {   /* short tails and long ones */
                node_leaf_settle(n, NULL);
                CHECK(n->sorted == n->num, "settled");
                expect_same(n, m, "after settling");
                check_searches(n, m);
            }
        }
        free(m); free(n);
    }
}

/* the same in a leaf of records whose heads mostly tie: the order among equal heads is the records' */
typedef struct { uint8_t len; uint8_t bytes[15]; } tail_rec_t;
static sp_key_ref tail_key_of(uint64_t val, void *ctx) { (void)ctx; const tail_rec_t *r = (const tail_rec_t *)(uintptr_t)val; return (sp_key_ref){r->bytes, r->len}; }
static int tail_rec_cmp(const void *a, const void *b)
{
    const tail_rec_t *x = *(tail_rec_t *const *)a, *y = *(tail_rec_t *const *)b;
    int c = memcmp(x->bytes, y->bytes, x->len < y->len ? x->len : y->len);
    return c ? c : (int)x->len - (int)y->len;
}
static void test_tail_records(void)
{
    const sp_kfn_t kf = {tail_key_of, NULL};
    static tail_rec_t recs[SP_CAP_REC];
    tail_rec_t *model[SP_CAP_REC];
    for (int round = 0; round < 200; round++) {
        node_t *n = aligned_alloc(SP_CACHE_LINE, SP_NODE_SIZE);
        memset(n, 0, SP_NODE_SIZE);
        node_init(n, 0, SP_KEY_MIN, SP_KEY_MAX);
        uint32_t count = 0;
        while (count < SP_CAP_REC) {
            tail_rec_t *r = &recs[count];
            /* a few heads (the first 4 bytes), then bytes that decide; lengths differ, some keys prefixes of others */
            r->len = (uint8_t)(round % 3 == 0 ? 4 + rnd() % 4 : 5 + rnd() % 10);
            memset(r->bytes, 0, sizeof r->bytes);
            for (int i = 0; i < r->len && i < (int)sizeof r->bytes; i++) r->bytes[i] = (uint8_t)(i < 4 ? 'a' + (i == 3 ? rnd() % (round % 5 + 1) : 0) : rnd() % (round % 3 == 0 ? 8 : 3));
            sp_key_t key = sp_key_from_bytes(r->bytes, r->len);
            uint32_t pos = node_leaf_find_opt(n, vl_load(&n->ctrl), n->num, key, &kf);
            if (pos < n->num) continue;                         /* the leaf holds it */
            node_leaf_append(n, key, (uint64_t)(uintptr_t)r, &kf);
            model[count++] = r;
            if (rnd() % (round % 4 == 1 ? 3 : 50) == 0 || count == SP_CAP_REC) {
                node_leaf_settle(n, &kf);
                qsort(model, count, sizeof *model, tail_rec_cmp);
                CHECK(n->sorted == n->num && n->num == count, "settled: %u of %u, %u in the model", n->sorted, n->num, count);
                for (uint32_t i = 0; i < count; i++) {
                    sp_key_t k = sp_key_from_bytes(model[i]->bytes, model[i]->len);
                    CHECK(node_vals(n, &kf)[i].val == (uint64_t)(uintptr_t)model[i], "entry %u is the model's", i);
                    CHECK(node_hd(n, SP_REC_W, i) == node_hkey(k, 0, SP_REC_W) && ((const uint8_t *)node_tags(n, SP_REC_W))[i] == sp_tag(k), "entry %u: head and tag", i);
                    CHECK(node_leaf_lower_bound(n, k, &kf) == i && node_leaf_find_opt(n, vl_load(&n->ctrl), n->num, k, &kf) == i, "entry %u is found at its place", i);
                }
            }
        }
        free(n);
    }
}

/* internal-node routing with real child pointers */
static void test_inner(void)
{
    enum { NK = SP_ICAP < 16 ? SP_ICAP : 16 };          /* an internal node holds SP_ICAP */
    node_t *kids[NK], *in = new_node(1, 0, UINT64_MAX);
    for (int i = 0; i < NK; i++) {
        kids[i] = new_node(0, 100 * i, 100 * (i + 1));
        node_insert_at(in, (uint32_t)i, KK(100 * i), (slot_t){.kid = kids[i]}, NULL);   /* keys[0] == lo == 0 */
    }
    for (uint64_t key = 0; key < 100 * NK; key += 7) {
        node_t *c = node_slots(in, NULL)[node_route(in, KK(key))].kid;
        CHECK(node_covers(c, KK(key)), "key %lu routed to [%lu,%lu)", (unsigned long)key, (unsigned long)KU(c->lo), (unsigned long)KU(c->hi));
    }
    CHECK(node_slots(in, NULL)[node_route(in, KK(5000))].kid == kids[NK - 1], "above the last separator -> last child");
    for (int i = 0; i < NK; i++) free(kids[i]);
    free(in);
}

int main(void)
{
    test_layout();
    test_search_and_insert();
    test_remove_and_split();
    test_tail();
    test_tail_records();
    test_inner();
    return TEST_DONE();
}
