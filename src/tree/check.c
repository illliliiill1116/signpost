/*
 * check.c -- structural invariant checker. Not a hot path: tests call it after
 * every batch of operations, so a broken invariant is caught near its cause.
 * Requires exclusive access to the tree.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"

#define K(x) ((unsigned long long)sp_key_proj(x))   /* a key, for a message (its head) */

static int cmp_ptr(const void *a, const void *b)
{
    uintptr_t x = *(const uintptr_t *)a, y = *(const uintptr_t *)b;
    return x < y ? -1 : x > y;
}

/* a stored key's copy (tree/keys.h), for the one-owner check */
static void own(uintptr_t **v, size_t *n, size_t *cap, sp_key_t k)
{
    if (!sp_key_ptr(k)) return;
    if (*n == *cap) {
        *cap = *cap ? 2 * *cap : 1024;
        *v = realloc(*v, *cap * sizeof **v);
        if (!*v) abort();
    }
    (*v)[(*n)++] = (uintptr_t)sp_key_ptr(k);
}

int sp_check(sp_t *t, sp_stats_t *st, char *err, size_t errlen)
{
    sp_stats_t local;
    if (!st) st = &local;
    memset(st, 0, sizeof *st);
    st->height = t->height;
    uintptr_t *owned = NULL;
    size_t     nowned = 0, capowned = 0;
    int        rc = 0;
#define FAIL(...)                                    \
    do {                                             \
        snprintf(err, errlen, __VA_ARGS__);          \
        rc = -1;                                     \
        goto out;                                    \
    } while (0)

    if (t->height < 1 || t->height > SP_MAX_HEIGHT) FAIL("height %u out of range", t->height);

    for (unsigned l = 0; l < t->height; l++) {
        node_t *first = t->head[l];
        if (!first) FAIL("level %u: no head", l);
        if (!sp_key_eq(first->lo, SP_KEY_MIN)) FAIL("level %u: head lo %llu != MIN", l, K(first->lo));

        /* this level's entries (if internal), read in order, must name exactly the nodes of level l-1 */
        node_t *expect_child = l ? t->head[l - 1] : NULL;

        for (node_t *n = first; n; n = n->next) {
            st->nodes[l]++;
            if (n->level != l)       FAIL("level %u: node has level field %u", l, n->level);
            if (n->owner != t->id)   FAIL("level %u: wrong owner %u", l, n->owner);
            if (l && n->pfx > (t->kf ? (unsigned)sp_key_cpl(n->lo, n->hi) : 0))
                FAIL("level %u: prefix length %u, its fences share only %u bytes", l, n->pfx, (unsigned)sp_key_cpl(n->lo, n->hi));
            if (n->num > node_cap(n, t->kf)) FAIL("level %u: num %u > CAP", l, n->num);
            if (n->next ? !sp_key_eq(n->hi, n->next->lo) : !sp_key_eq(n->hi, SP_KEY_MAX))
                FAIL("level %u: fence chain broken at lo=%llu hi=%llu", l, K(n->lo), K(n->hi));
            if (!sp_key_lt(n->lo, n->hi)) FAIL("level %u: empty range [%llu,%llu)", l, K(n->lo), K(n->hi));
            own(&owned, &nowned, &capowned, n->lo);
            own(&owned, &nowned, &capowned, n->hi);

            if (l == 0) {
                sp_key_t prev = SP_KEY_MIN;
                unsigned share = t->kf ? (unsigned)sp_key_cpl(n->lo, n->hi) : 0;
                if (n->pfx > share) FAIL("leaf: prefix length %u, its fences share only %u bytes", n->pfx, share);
                if (n->sorted > n->num) FAIL("leaf: %u sorted entries of %u", n->sorted, n->num);
                for (uint32_t i = 0; i < n->num; i++) {
                    unsigned w  = SP_LW(t->kf);
                    uint64_t hd = node_hd(n, w, i);
                    sp_key_t k  = node_leaf_key(t->kf, hd, node_vals(n, t->kf)[i].val);
                    if (node_hkey(k, n->pfx, w) != hd)
                        FAIL("leaf: head %llx is not the key's (%llx)", (unsigned long long)hd, (unsigned long long)node_hkey(k, n->pfx, w));
                    if (!sp_key_valid(k))     FAIL("leaf: invalid key stored");
                    if (!sp_key_le(n->lo, k) || !sp_key_lt(k, n->hi))
                        FAIL("leaf: key %llu outside [%llu,%llu)", K(k), K(n->lo), K(n->hi));
                    if (i && i < n->sorted && !sp_key_lt(prev, k)) FAIL("leaf: keys not strictly ascending at %u", i);
                    if (((const uint8_t *)node_tags(n, SP_LW(t->kf)))[i] != sp_tag(k)) FAIL("leaf: tag of key %llu is stale", K(k));
                    prev = k;
                }
                st->keys += n->num;
            } else {
                const sp_key_t *k = node_ikeys(n);
                if (n->num == 0 || !sp_key_eq(k[0], n->lo)) FAIL("level %u: internal node must start with its own lo", l);
                for (uint32_t i = 0; i < n->num; i++) {
                    own(&owned, &nowned, &capowned, k[i]);
                    if (node_iheads(n)[i] != sp_key_head(k[i], n->pfx))
                        FAIL("level %u: head of separator %llu is not its bytes from %u", l, K(k[i]), n->pfx);
                    if (!sp_key_le(n->lo, k[i]) || !sp_key_lt(k[i], n->hi))
                        FAIL("level %u: key %llu outside [%llu,%llu)", l, K(k[i]), K(n->lo), K(n->hi));
                    if (i && !sp_key_lt(k[i - 1], k[i])) FAIL("level %u: keys not strictly ascending at %u", l, i);
                    node_t *kid = node_kids(n)[i].kid;
                    if (kid != expect_child)          FAIL("level %u: entry %llu names the wrong child", l, K(k[i]));
                    if (!sp_key_eq(k[i], kid->lo))    FAIL("level %u: separator %llu != child lo %llu", l, K(k[i]), K(kid->lo));
                    expect_child = kid->next;
                }
            }
        }
        if (l > 0 && expect_child) FAIL("level %u: children of level %u not all referenced", l, l - 1);
    }
    st->unlinked = t->unlinked;
    st->unlinked_inner = t->unlinked_inner;
    st->shifted  = t->shifted;
    if (t->head[t->height - 1]->next) FAIL("top level has more than one node");
    qsort(owned, nowned, sizeof *owned, cmp_ptr);
    for (size_t i = 1; i < nowned; i++)
        if (owned[i] == owned[i - 1]) FAIL("a key copy has two owners (%p)", (void *)owned[i]);
out:
    free(owned);
    return rc;
#undef FAIL
}
