/* get.c -- point lookup */
#include <stdio.h>
#include <stdlib.h>
#include "tree/tree.h"
#include "tree/walk.h"

/*
 * Look key up in leaf, read under v: 1 found (*x: its value), 0 absent, or LEAF_RETRY. Compiled for each
 * kind of tree (kf NULL: 8-byte keys), so the leaf layout is a constant.
 */
static inline __attribute__((always_inline)) int leaf_get(const sp_kfn_t *kf, node_t *leaf, uint64_t v, sp_key_t key, uint64_t *x)
{
    uint32_t num = node_clamp_num(SP_RD(leaf->num), kf);
    uint32_t pos = node_leaf_find_opt(leaf, v, num, key, kf);
    if (pos == SP_RESTART) return LEAF_RETRY;
    int found = pos < num;
    if (found) {
        SP_TOUCH(&node_vals(leaf, kf)[pos], sizeof(slot_t));
        *x = SP_RD_ACQ(node_vals(leaf, kf)[pos].val);
    }
    if (!vl_valid(&leaf->ctrl, v)) return LEAF_RETRY;
    return found;
}

/* any landing: walks, descents, retries; kept out of line so that sp_get's own frame stays small */
static __attribute__((noinline)) int get_impl(sp_t *t, sp_key_t key, node_t *cand, uint64_t *val)
{
    node_t  *path[SP_MAX_HEIGHT];
    uint64_t versions[SP_MAX_HEIGHT];
    hint_obs_t obs;
    uint64_t v = 0, x = 0;
    node_t  *leaf = land_given(t, key, cand, &v, &obs);
    int      r = leaf ? leaf_get(t->kf, leaf, v, key, &x) : LEAF_RETRY;
    if (leaf && r < 0) land_failed(&obs);
    while (r < 0) {
        descend(t, key, path, versions);
        leaf = path[0];
        r = leaf_get(t->kf, leaf, versions[0], key, &x);
    }
    land_done(t, SP_OP_GET, key, &obs, leaf);
    if (r && val) *val = x;
    return r;
}

/*
 * The common case: the model's candidate cand is the leaf that covers the key (land_leaf), then the
 * lookup and the observation of a direct hit, all without a store (stores are what limits how many
 * lookups the CPU overlaps). Anything else (no candidate, a node above the leaves, a step right, a lock, a torn read):
 * SLOW_PATH, and get_impl does it all again from the same candidate. Not under SP_FEAT_METER, whose
 * counters belong to land_done.
 */
static inline __attribute__((always_inline)) int get_fast(sp_t *t, const sp_kfn_t *kf, sp_key_t key, node_t *cand, uint64_t *val)
{
#if SP_FEAT_METER
    (void)t; (void)kf; (void)key; (void)cand; (void)val;
    return SLOW_PATH;
#else
    uint64_t v, x = 0;
    node_t  *n = land_leaf(t, key, cand, &v, kf != NULL);   /* lazy (8-byte keys: a tie is the key itself, cheap) */
    if (!n) return SLOW_PATH;
    int r = leaf_get(kf, n, v, key, &x);
    if (r < 0 || (!r && kf && !land_leaf_covers(n, v, key))) return SLOW_PATH;   /* absent: only if the key is in n's range */
    land_leaf_done(t, key, n);
    if (r && val) *val = x;
    return r;
#endif
}

/* a valid key (callers check it) */
static inline __attribute__((always_inline)) int get_valid(sp_t *t, sp_key_t key, uint64_t *val)
{
    ebr_enter();
    node_t *cand = land_ask(t, key);
    int     r    = !t->kf ? get_fast(t, NULL, key, cand, val) : get_fast(t, t->kf, key, cand, val);   /* 8-byte keys: a copy without key_of */
    if (r == SLOW_PATH) r = get_impl(t, key, cand, val);
    ebr_exit();
    return r;
}

int sp_get_key(sp_t *t, sp_key_t key, uint64_t *val) { return sp_key_valid(key) ? get_valid(t, key, val) : 0; }
int sp_get_u64(sp_t *t, uint64_t key, uint64_t *val) { return get_valid(t, sp_key_from_u64(key), val); }

int sp_get(sp_t *t, const void *key, size_t len, uint64_t *val)
{
    if (len < 1 || len > SP_KEY_MAX_LEN || !sp_key_ptr_ok(key) || (!t->kf && len != 8)) return -1;
    return get_valid(t, sp_key_from_bytes(key, len), val);      /* len 1..max and a good pointer: a valid key */
}
