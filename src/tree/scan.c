/* scan.c -- range scan along the leaf chain */
#include <stdio.h>
#include <stdlib.h>
#include "tree/tree.h"
#include "tree/walk.h"

/*
 * Walk the leaf chain. `cur` is the first key still wanted; it only moves
 * forward, and only after the leaf that covers it has been read and validated,
 * so a retry never repeats or skips an entry. Between leaves the walk follows
 * `next` hand-over-hand (the next version is loaded before the current leaf is
 * validated); when anything looks off it falls back to a fresh descent to `cur`.
 * Compiled once for each kind of tree (kf NULL: 8-byte keys), so the leaf layout is a constant.
 */
static inline __attribute__((always_inline)) size_t scan_impl(sp_t *t, const sp_kfn_t *kf, sp_key_t from, uint64_t *vals, uint64_t *keys, size_t max)
{
    node_t  *nd[SP_MAX_HEIGHT];
    uint64_t nv[SP_MAX_HEIGHT];
    node_t  *leaf = NULL;
    uint64_t v = 0;
    size_t   n = 0;
    sp_key_t cur = from;                        /* a leaf's hi (its copy stays readable: EBR) or the caller's key */
    int      chained = 0;                       /* leaf came from a `next` pointer: its lo must equal cur */
    int      first = 1;                         /* only the first leaf may come from the hint */

    while (n < max) {
        if (!leaf) {
            hint_obs_t o;
            if (first && (leaf = land(t, cur, &v, &o)) != NULL) {
                /* the start leaf from the hint; if it fails validation below, descend */
            } else {
                descend(t, cur, nd, nv);
                leaf = nd[0];
                v = nv[0];
            }
            first = 0;
            chained = 0;
        }
        uint32_t num = node_clamp_num(SP_RD(leaf->num), kf);
        uint32_t pos = node_leaf_lower_bound_opt(leaf, v, num, cur, kf);
        if (pos == SP_RESTART) {
            leaf = NULL;
            continue;
        }
        size_t   cnt = num - pos;
        if (cnt > max - n) cnt = max - n;
        const slot_t *lv = node_vals(leaf, kf) + pos;      /* (out of the loop: each acquire load is a barrier) */
        SP_TOUCH_PAR(lv, cnt * sizeof(slot_t));
        for (size_t i = 0; i < cnt; i++) vals[n + i] = SP_RD_ACQ(lv[i].val);
        if (keys) {                                       /* a tree of 8-byte keys: the heads are the keys */
            SP_TOUCH_PAR(&node_heads(leaf)[pos], cnt * 8);
            for (size_t i = 0; i < cnt; i++) keys[n + i] = SP_RD(node_heads(leaf)[pos + i]);
        }
        sp_key_t hi   = sp_key_rd(leaf->hi);
        sp_key_t lo   = sp_key_rd(leaf->lo);
        node_t  *next = SP_RD_ACQ(leaf->next);
        uint64_t next_v = next ? vl_load(&next->ctrl) : 0;
        if (!vl_valid(&leaf->ctrl, v) || (chained && !sp_key_eq(lo, cur))) {   /* validated first: lo's bytes are safe */
            leaf = NULL;                        /* torn, or not the leaf we meant: descend again */
            continue;
        }
        n += cnt;
        if (n == max || sp_key_pinf(hi)) break;
        cur = hi;                               /* everything below hi has been seen */
        if (!next || (next_v & VL_WRITER)) {
            if (next) vl_wait(&next->ctrl);
            leaf = NULL;
            continue;
        }
        leaf = next;
        v = next_v;
        chained = 1;
    }
    return n;
}

size_t sp_scan_key(sp_t *t, sp_key_t from, uint64_t *vals, uint64_t *keys, size_t max)
{
    if (!max || sp_key_pinf(from)) return 0;
    ebr_enter();
    size_t r = !t->kf ? scan_impl(t, NULL, from, vals, keys, max) : scan_impl(t, t->kf, from, vals, keys, max);
    ebr_exit();
    return r;
}

size_t sp_scan(sp_t *t, const void *from, size_t len, uint64_t *vals, size_t max)
{
    if (len > SP_KEY_MAX_LEN || !sp_key_ptr_ok(from)) return 0;
    return sp_scan_key(t, len ? sp_key_from_bytes(from, len) : SP_KEY_MIN, vals, NULL, max);
}

/* a tree of 8-byte keys: each entry's head is its key */
size_t sp_scan_u64(sp_t *t, uint64_t from, sp_kv_t *out, size_t max)
{
    uint64_t vals[256], keys[256];
    size_t   n = 0;
    sp_key_t k = sp_key_from_u64(from);
    while (n < max) {
        size_t want = max - n < 256 ? max - n : 256, got = sp_scan_key(t, k, vals, keys, want);
        for (size_t i = 0; i < got; i++) out[n + i] = (sp_kv_t){keys[i], vals[i]};
        n += got;
        if (got < want || keys[got - 1] == UINT64_MAX) break;
        k = sp_key_from_u64(keys[got - 1] + 1);
    }
    return n;
}
