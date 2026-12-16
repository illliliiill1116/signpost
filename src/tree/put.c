/* put.c -- insert / update; a full leaf shifts (shift.c) or splits (split.c) */
#include "tree/smo.h"
#include "tree/walk.h"

/* leaf_put: no room in the leaf, it must split (put_impl) */
enum { LEAF_FULL = -2 };

/*
 * Write key into leaf, read under v, if that needs no split: 1 inserted, 0 updated (*old: the value it
 * replaced), LEAF_RETRY, or LEAF_FULL. The key is looked for optimistically, as by a get (in a tree with
 * key_of, records are read after validating), and the lock is taken with the version the search ran
 * under, which makes what it found exact: the key's entry, or that the leaf does not hold it. An insert
 * then goes after the leaf's last entry (node.h, a leaf's tail): no place is looked for, nothing moves,
 * and no other record is read under the lock.
 *
 * An update takes the leaf's update lock instead of its version (node/layout.h, node_ulock): it stores one
 * value, and the version, whose cache line every operation on the leaf reads, is not written at all.
 * Readers see the value old or new and are not sent back. Under updates of a few hot keys from many
 * cores, locking the version made that line move between cores, and sockets, at every update: on two
 * sockets that cost 2.4 times the throughput of YCSB A at 48 threads (eval/out/epyc-7402).
 */
static inline __attribute__((always_inline)) int leaf_put(const sp_kfn_t *kf, node_t *leaf, uint64_t v, sp_key_t key, uint64_t val, uint64_t *old)
{
    uint32_t num = node_clamp_num(SP_RD(leaf->num), kf);
    uint32_t pos = node_leaf_find_opt(leaf, v, num, key, kf);
    if (pos == SP_RESTART) return LEAF_RETRY;
    if (pos < num) {                                      /* an update */
        if (v & VL_WRITER) return LEAF_RETRY;
        node_ulock_take(leaf);
        if (__atomic_load_n(&leaf->ctrl, __ATOMIC_SEQ_CST) != v) {
            node_ulock_give(leaf);
            vl_wait(&leaf->ctrl);
            return LEAF_RETRY;
        }
        SP_ASSERT(node_covers(leaf, key));
        if (old) *old = SP_RD(node_vals(leaf, kf)[pos].val);   /* the replaced value (its record: sp_retire) */
        SP_WR_REL(node_vals(leaf, kf)[pos].val, val);
        node_ulock_give(leaf);
        return 0;
    }
    if (num >= node_leaf_cap(kf)) return vl_valid(&leaf->ctrl, v) ? LEAF_FULL : LEAF_RETRY;
    if (!vl_upgrade(&leaf->ctrl, v)) {
        vl_wait(&leaf->ctrl);
        return LEAF_RETRY;
    }
    SP_ASSERT(node_covers(leaf, key));
    node_leaf_append(leaf, key, val, kf);
    vl_unlock(&leaf->ctrl);
    return 1;
}

/* full: the fast path landed on cand, the key's leaf, and found no room in it (the landing is not made again) */
static __attribute__((noinline)) int put_impl(sp_t *t, sp_key_t key, node_t *cand, int full, uint64_t val, uint64_t *old)
{
    node_t  *path[SP_MAX_HEIGHT];
    uint64_t versions[SP_MAX_HEIGHT];
    pool_t   pool;
    pool.count = pool.used = 0;

    /* through the hint: everything an in-leaf write needs is the leaf itself */
    hint_obs_t obs = obs_new(cand, SP_OBS_HIT);
    uint64_t   v = 0;
    node_t    *leaf = full ? NULL : land_given(t, key, cand, &v, &obs);
    int        r;
    if (leaf) {
        r = leaf_put(t->kf, leaf, v, key, val, old);
        if (r >= 0) {
            land_done(t, SP_OP_PUT, key, &obs, leaf);
            return r;
        }
        if (r == LEAF_RETRY) land_failed(&obs);           /* the leaf changed under us */
    }

    for (;;) {
        unsigned height = descend(t, key, path, versions);
        r = leaf_put(t->kf, path[0], versions[0], key, val, old);
        if (r >= 0) {
            land_done(t, SP_OP_PUT, key, &obs, path[0]);  /* tells the model where the key really lives */
            break;
        }
        if (r == LEAF_FULL && height > 1) {
            int shifted = leaf_shift(t, path, versions);
            if (shifted) continue;                        /* moved (or changed): descend again, now with room */
        }
        if (r == LEAF_FULL && put_split(t, key, val, path, versions, height, &pool)) {
            land_done(t, SP_OP_PUT, key, &obs, NULL);     /* the model learns of splits through on_split */
            r = 1;
            break;
        }
    }
    pool_release(&pool);
    return r;
}

/*
 * As get_fast: the model names the leaf and the write fits in it. A full leaf: LEAF_FULL, and put_impl
 * goes on from there. Anything else (no candidate, a changed leaf): SLOW_PATH, and put_impl does it all
 * again from the same candidate. put_impl's frame (descent stacks, node pool) stays out of the common case.
 */
static inline __attribute__((always_inline)) int put_fast(sp_t *t, const sp_kfn_t *kf, sp_key_t key, node_t *cand, uint64_t val, uint64_t *old)
{
    uint64_t v;
    node_t  *n = land_leaf(t, key, cand, &v, 0);
    if (!n) return SLOW_PATH;
    int r = leaf_put(kf, n, v, key, val, old);
    if (r < 0) return r == LEAF_FULL ? LEAF_FULL : SLOW_PATH;
    land_leaf_done(t, SP_OP_PUT, key, n);
    return r;
}

int sp_put_key(sp_t *t, sp_key_t key, uint64_t val, uint64_t *old)
{
    if (!sp_key_valid(key)) return -1;
    ebr_enter();
    node_t *cand = land_ask(t, key);
    int     r    = !t->kf ? put_fast(t, NULL, key, cand, val, old) : put_fast(t, t->kf, key, cand, val, old);   /* 8-byte keys: a copy without key_of */
    if (r < 0) r = put_impl(t, key, cand, r == LEAF_FULL, val, old);
    ebr_exit();
    return r;
}

int sp_put_u64(sp_t *t, uint64_t key, uint64_t val) { return sp_put_key(t, sp_key_from_u64(key), val, NULL); }

int sp_put(sp_t *t, const void *key, size_t len, uint64_t val, uint64_t *old)
{
    if (!key_arg_ok(t, key, len)) return -1;
    sp_key_t k = sp_key_from_bytes(key, len);
    SP_ASSERT(!t->kf || sp_key_eq(node_leaf_key(t->kf, k.h, val), k));   /* the record holds this key */
    return sp_put_key(t, k, val, old);
}
