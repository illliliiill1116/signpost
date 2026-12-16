/* scan.c -- range scan along the leaf chain */
#include "tree/tree.h"
#include "tree/walk.h"

/*
 * leaf, read under *v, seemed to have a tail: settle it. 1: done, and *v is the version this very unlock
 * gave it, so that what the scan knew of the leaf under the old one (that it is the leaf covering cur)
 * still holds under the new one: a version loaded afresh could be a later writer's, of a leaf that has
 * split since and no longer reaches cur. 0: it changed or is being written.
 */
static __attribute__((noinline)) int scan_settle(node_t *leaf, uint64_t *v, const sp_kfn_t *kf)
{
    if (!vl_upgrade(&leaf->ctrl, *v)) {
        vl_wait(&leaf->ctrl);
        return 0;
    }
    node_leaf_quiesce(leaf);
    node_leaf_settle(leaf, kf);             /* locked with the version the leaf was reached under: a leaf of this tree */
    vl_unlock(&leaf->ctrl);
    *v = vl_unlocked(*v);
    return 1;
}

/*
 * Walk the leaf chain. `cur` is the first key still wanted; it only moves
 * forward, and only after the leaf that covers it has been read and validated,
 * so a retry never repeats or skips an entry. Between leaves the walk follows
 * `next` hand-over-hand (the next version is loaded before the current leaf is
 * validated); when anything looks off it falls back to a fresh descent to `cur`.
 * A leaf with a tail (node.h) is settled first, under its lock, taken with the version the leaf was read
 * under: the one write a scan makes, the sort that the inserts into that leaf since the last scan left out.
 * Compiled once for each kind of tree (kf NULL: 8-byte keys), so the leaf layout is a constant.
 *
 *     leaves    [ a  b  c ] ---next---> [ d  e ] ---next---> [ f  g  h ]
 *                   ^ cur                 copied whole        up to max
 *               copy from cur on, validate, then cur = hi: the next leaf must start exactly there
 */
static inline __attribute__((always_inline)) size_t scan_impl(sp_t *t, const sp_kfn_t *kf, sp_key_t from, uint64_t *vals, uint64_t *keys, size_t max)
{
    node_t  *path[SP_MAX_HEIGHT];
    uint64_t versions[SP_MAX_HEIGHT];
    node_t  *leaf = NULL;
    uint64_t v = 0;
    size_t   got = 0;                           /* values copied so far */
    sp_key_t cur = from;                        /* a leaf's hi (its copy stays readable: EBR) or the caller's key */
    int      chained = 0;                       /* leaf came from a `next` pointer: its lo must equal cur */
    int      first = 1;                         /* only the first leaf may come from the hint */

    while (got < max) {
        if (!leaf) {
            hint_obs_t obs;
            leaf = first ? land(t, cur, &v, &obs) : NULL;   /* the start leaf from the hint; if it fails validation below, descend */
            if (!leaf) {
                descend(t, cur, path, versions);
                leaf = path[0];
                v = versions[0];
            }
            first = 0;
            chained = 0;
        }
        uint32_t num = node_clamp_num(SP_RD(leaf->num), kf);
        if (__builtin_expect(SP_RD(leaf->sorted) != num, 0)) {   /* a tail (or a torn read): in order first */
            if (!scan_settle(leaf, &v, kf)) leaf = NULL;
            continue;
        }
        uint32_t pos = node_leaf_lower_bound_opt(leaf, v, num, cur, kf);
        if (pos == SP_RESTART) {
            leaf = NULL;
            continue;
        }
        size_t take = num - pos;
        if (take > max - got) take = max - got;
        const slot_t *leaf_vals = node_vals(leaf, kf) + pos;   /* (out of the loop: each acquire load is a barrier) */
        for (size_t i = 0; i < take; i++) vals[got + i] = SP_RD_ACQ(leaf_vals[i].val);
        if (keys) {                                       /* a tree of 8-byte keys: the heads are the keys */
            for (size_t i = 0; i < take; i++) keys[got + i] = SP_RD(node_heads(leaf)[pos + i]);
        }
        sp_key_t hi   = sp_key_rd(leaf->hi);
        sp_key_t lo   = sp_key_rd(leaf->lo);
        node_t  *next = SP_RD_ACQ(leaf->next);
        uint64_t next_version = next ? vl_load(&next->ctrl) : 0;
        if (!vl_valid(&leaf->ctrl, v) || (chained && !sp_key_eq(lo, cur))) {   /* validated first: lo's bytes are safe */
            leaf = NULL;                        /* torn, or not the leaf we meant: descend again */
            continue;
        }
        got += take;
        if (got == max || sp_key_pinf(hi)) break;
        cur = hi;                               /* everything below hi has been seen */
        if (!next || (next_version & VL_WRITER)) {
            if (next) vl_wait(&next->ctrl);
            leaf = NULL;
            continue;
        }
        leaf = next;
        v = next_version;
        chained = 1;
    }
    return got;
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

/* a tree of 8-byte keys: each entry's head is its key; the scan goes in batches of 256 */
size_t sp_scan_u64(sp_t *t, uint64_t from, sp_kv_t *out, size_t max)
{
    uint64_t vals[256], keys[256];
    size_t   filled = 0;                        /* pairs written to out */
    sp_key_t k = sp_key_from_u64(from);
    while (filled < max) {
        size_t want = max - filled < 256 ? max - filled : 256, got = sp_scan_key(t, k, vals, keys, want);
        for (size_t i = 0; i < got; i++) out[filled + i] = (sp_kv_t){keys[i], vals[i]};
        filled += got;
        if (got < want || keys[got - 1] == UINT64_MAX) break;   /* the end of the tree */
        k = sp_key_from_u64(keys[got - 1] + 1);
    }
    return filled;
}
