/* put.c -- insert / update; a full leaf shifts (shift.c) or splits (split.c) */
#include "tree/smo.h"
#include "tree/walk.h"

/* leaf_put: no room in the leaf, it must split (put_impl) */
enum { LEAF_FULL = -2 };

/*
 * Write key into leaf, read under v, if that needs no split: 1 inserted, 0 updated (*old: the value it
 * replaced), LEAF_RETRY, or LEAF_FULL. With 8-byte keys the search is optimistic and the lock is taken
 * with the version it ran under. With keys in records an update is found optimistically too, as by a get
 * (records are read after validating), then locked with that version, which makes it exact; holding the
 * lock over a record miss is what serializes updates of a hot leaf. An insert there searches again under
 * the lock: telling two equal heads apart reads records, which is safe only on a node known to be current.
 */
static inline __attribute__((always_inline)) int leaf_put(const sp_kfn_t *kf, node_t *leaf, uint64_t v, sp_key_t key, uint64_t val, uint64_t *old)
{
    uint32_t num = node_clamp_num(SP_RD(leaf->num), kf);
    uint32_t pos = node_leaf_find_opt(leaf, v, num, key, kf);     /* an update needs no more */
    if (pos == SP_RESTART) return LEAF_RETRY;
    int found = pos < num;
    if (!kf) {
        if (!found) pos = node_leaf_lower_bound_opt(leaf, v, num, key, NULL);   /* an insert, its position */
        if (!vl_valid(&leaf->ctrl, v)) return LEAF_RETRY;
        if (!found && num >= SP_CAP) return LEAF_FULL;
    }
    if (!vl_upgrade(&leaf->ctrl, v)) {
        vl_wait(&leaf->ctrl);
        return LEAF_RETRY;
    }
    /* locked with the version the search ran under: what it found is exact */
    if (kf && !found) {                                     /* an insert in a leaf of records: search again */
        num   = leaf->num;
        pos   = node_leaf_lower_bound(leaf, key, kf);
        found = pos < num && node_leaf_holds(leaf, pos, key, kf);
        if (!found && num >= SP_CAP_REC) {
            vl_abort(&leaf->ctrl, v);
            return LEAF_FULL;
        }
    }
    SP_ASSERT(node_covers(leaf, key));
    if (found) {
        SP_TOUCH(&node_vals(leaf, kf)[pos], sizeof(slot_t));
        if (old) *old = node_vals(leaf, kf)[pos].val;     /* the replaced value (its record: sp_retire) */
        SP_WR_REL(node_vals(leaf, kf)[pos].val, val);
        /* A quiet update: only the value changed, one atomic store, so the version goes back as it was and
         * optimistic readers of the leaf (which see the value old or new) are not sent back. Under a skewed
         * update-heavy load every update of a hot leaf would otherwise restart all its readers (Masstree
         * updates values the same way). */
        vl_abort(&leaf->ctrl, v);
        return 0;
    }
    node_insert_at(leaf, pos, key, (slot_t){.val = val}, kf);
    vl_unlock(&leaf->ctrl);
    return 1;
}

static __attribute__((noinline)) int put_impl(sp_t *t, sp_key_t key, node_t *cand, uint64_t val, uint64_t *old)
{
    node_t  *path[SP_MAX_HEIGHT];
    uint64_t versions[SP_MAX_HEIGHT];
    pool_t   pool;
    pool.count = pool.used = 0;

    /* through the hint: everything an in-leaf write needs is the leaf itself */
    hint_obs_t obs;
    uint64_t   v = 0;
    node_t    *leaf = land_given(t, key, cand, &v, &obs);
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
 * As get_fast: the model names the leaf and the write fits in it. Anything else (no candidate, a
 * changed leaf, a full one): SLOW_PATH, and put_impl does it all again from the same candidate (a split
 * lands twice; one in ~SP_CAP/2 inserts). put_impl's frame (descent stacks, node pool) stays out of the
 * common case.
 */
static inline __attribute__((always_inline)) int put_fast(sp_t *t, const sp_kfn_t *kf, sp_key_t key, node_t *cand, uint64_t val, uint64_t *old)
{
#if SP_FEAT_METER
    (void)t; (void)kf; (void)key; (void)cand; (void)val; (void)old;
    return SLOW_PATH;
#else
    uint64_t v;
    node_t  *n = land_leaf(t, key, cand, &v, 0);
    if (!n) return SLOW_PATH;
    int r = leaf_put(kf, n, v, key, val, old);
    if (r < 0) return SLOW_PATH;
    land_leaf_done(t, key, n);
    return r;
#endif
}

int sp_put_key(sp_t *t, sp_key_t key, uint64_t val, uint64_t *old)
{
    if (!sp_key_valid(key)) return -1;
    ebr_enter();
    node_t *cand = land_ask(t, key);
    int     r    = !t->kf ? put_fast(t, NULL, key, cand, val, old) : put_fast(t, t->kf, key, cand, val, old);   /* 8-byte keys: a copy without key_of */
    if (r == SLOW_PATH) r = put_impl(t, key, cand, val, old);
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
