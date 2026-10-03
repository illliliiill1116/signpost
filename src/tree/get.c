/* get.c -- point lookup */
#include <stdio.h>
#include <stdlib.h>
#include "tree/tree.h"
#include "tree/walk.h"

/* any landing: walks, descents, retries; kept out of line so that sp_get's own frame stays small */
static __attribute__((noinline)) int get_impl(sp_t *t, sp_key_t key, uint64_t *val)
{
    if (!sp_key_valid(key)) return 0;
    node_t  *nd[SP_MAX_HEIGHT];
    uint64_t nv[SP_MAX_HEIGHT];
    hint_obs_t o;
    uint64_t hv = 0;
    node_t  *leaf = land(t, key, &hv, &o);
    int      hinted = leaf != NULL;
    for (;;) {
        uint64_t v;
        if (leaf) {
            v = hv;
        } else {
            unsigned h = descend(t, key, nd, nv);
            o.above = h > 1 ? nd[1] : NULL;
            leaf = nd[0];
            v = nv[0];
        }
        uint32_t num = node_clamp_num(SP_RD(leaf->num), t->kf);
        int      found;
        uint32_t pos = leaf_find_opt(t, leaf, v, num, key, &found);
        if (pos != SP_RESTART && found) SP_TOUCH(&node_vals(leaf, t->kf)[pos], sizeof(slot_t));
        uint64_t x     = pos != SP_RESTART && found ? SP_RD_ACQ(node_vals(leaf, t->kf)[pos].val) : 0;
        if (pos == SP_RESTART || !vl_valid(&leaf->ctrl, v)) {
            if (hinted) { land_failed(&o); hinted = 0; }
            leaf = NULL;
            continue;
        }
        land_done(t, SP_OP_GET, key, &o, leaf);
        if (found && val) *val = x;
        return found;
    }
}

/*
 * The common case: the model names the leaf that covers the key (land_leaf), then the lookup and the
 * observation of a direct hit, all without a store (stores are what limits how many lookups the CPU
 * overlaps). Anything else (no candidate, a node above the leaves, a step right, a lock, a torn read):
 * -1, and get_impl does it all again. Not under SP_FEAT_METER, whose counters belong to land_done.
 */
static inline __attribute__((always_inline)) int get_fast(sp_t *t, const sp_kfn_t *kf, sp_key_t key, uint64_t *val)
{
#if SP_FEAT_METER
    (void)t; (void)kf; (void)key; (void)val;
    return -1;
#else
    if (!sp_key_valid(key)) return 0;
    uint64_t v;
    node_t  *n = land_leaf(t, key, &v);
    if (!n) return -1;
    uint32_t num = node_clamp_num(SP_RD(n->num), kf);
    int      found;
    uint32_t pos = leaf_find_kf_opt(kf, n, v, num, key, &found);
    if (pos == SP_RESTART) return -1;
    uint64_t x   = found ? SP_RD_ACQ(node_vals(n, kf)[pos].val) : 0;
    if (!vl_valid(&n->ctrl, v)) return -1;
    land_leaf_done(t, key, n);
    if (found && val) *val = x;
    return found;
#endif
}

int sp_get_key(sp_t *t, sp_key_t key, uint64_t *val)
{
    ebr_enter();
    int r = !t->kf ? get_fast(t, NULL, key, val) : get_fast(t, t->kf, key, val);   /* 8-byte keys: a copy without key_of */
    if (r < 0) r = get_impl(t, key, val);
    ebr_exit();
    return r;
}

int sp_get_u64(sp_t *t, uint64_t key, uint64_t *val) { return sp_get_key(t, sp_key_from_u64(key), val); }

int sp_get(sp_t *t, const void *key, size_t len, uint64_t *val)
{
    if (len < 1 || len > SP_KEY_MAX_LEN || !sp_key_ptr_ok(key) || (!t->kf && len != 8)) return -1;
    return sp_get_key(t, sp_key_from_bytes(key, len), val);
}
