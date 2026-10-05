/* put.c -- insert / update, with splits and root growth */
#include <stdio.h>
#include <stdlib.h>
#include "tree/tree.h"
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

/*
 * The separator of a leaf split at mid: the shortest string above the left half's last key and no greater
 * than the right half's first (the first key cut after the first byte where they differ: docs/leaf.md P1),
 * so that it usually fits in a head and needs no copy. Trees of 8-byte keys take the first key as it is.
 */
static inline sp_key_t leaf_separator(sp_t *t, node_t *n, uint32_t mid)
{
    const slot_t *sl = node_vals(n, t->kf);
    if (!t->kf) return node_leaf_key(NULL, node_heads(n)[mid], sl[mid].val);
    sp_key_t a = node_record_key_(t->kf, sl[mid - 1].val), b = node_record_key_(t->kf, sl[mid].val);
    return sp_key_prefix(b, sp_key_cpl(a, b) + 1);
}

/*
 * Move the entries of the locked node n from mid on into the pre-locked private node s
 * and link s in as n's right neighbour. The caller adds (s->lo, s) one level up.
 * The separator is copied for s->lo and for n->hi; n's old hi moves to s.
 */
static inline void split_into(sp_t *t, node_t *n, node_t *s, uint32_t mid)
{
    sp_key_t sep = n->level ? node_ikeys(n)[mid] : leaf_separator(t, n, mid);
    node_init(s, n->level, key_own(sep), n->hi);
    SP_WR(s->owner, t->id);
    SP_WR(s->next, n->next);
    node_move_tail(n, s, mid, t->kf);
    sp_key_wr(n->hi, key_own(sep));
    if (!n->level && t->kf) {         /* each half's prefix (node.h): its fences share at least n's pfx bytes */
        unsigned p = n->pfx, pl = (unsigned)sp_key_cpl(n->lo, n->hi), pr = (unsigned)sp_key_cpl(s->lo, s->hi);
        if (pr >= p + SP_PFX_STEP) node_leaf_heads_at(s, t->kf, pr);
        else                       SP_WR(s->pfx, (uint16_t)p);
        if (pl >= p + SP_PFX_STEP) node_leaf_heads_at(n, t->kf, pl);
    }
    SP_WR_REL(n->next, s);            /* s is fully built; a reader finding it sees it locked */
}

/*
 * Where a full node splits, given that the new entry goes at `at`: at the median, except at the right end
 * of a level when the entry goes after every other (keys that arrive in order: timestamps, counters). Then
 * n keeps 90% (some room for keys that arrive a little late) and the new node, the level's last, takes the
 * rest: a median split there would leave every node behind half full. Only the last node of a level splits
 * so, so at most one node per level is below half full, and SP_MAX_HEIGHT's bound holds.
 */
static inline uint32_t split_point(const node_t *n, uint32_t at)
{
    return at == n->num && !n->next ? n->num - n->num / 10 : n->num / 2;
}

/* where key goes in the locked node n */
static inline uint32_t node_lower_bound(sp_t *t, node_t *n, sp_key_t key)
{
    return n->level ? node_inner_lower_bound(n, key) : node_leaf_lower_bound(n, key, t->kf);
}

static inline int node_full(node_t *n) { return SP_RD(n->num) >= SP_ICAP; }   /* internal nodes (the split path asks for nothing else) */

/* new nodes for a split, allocated and locked before any tree lock is taken; a retry keeps them */
typedef struct {
    node_t  *n[SP_MAX_HEIGHT + 1];
    unsigned count, used;
} pool_t;

static void pool_fill(pool_t *p, unsigned want)
{
    for (; p->count < want; p->count++) {
        p->n[p->count] = node_alloc();
        vl_lock(&p->n[p->count]->ctrl);
    }
}

static node_t *pool_take(pool_t *p) { return p->n[p->used++]; }

/* the nodes a split did not take go back, unpublished */
static void pool_release(pool_t *p)
{
    for (unsigned u = p->used; u < p->count; u++) {
        vl_unlock(&p->n[u]->ctrl);
        node_release(p->n[u]);
    }
}

/* lock nd[top..0] with the versions in nv, top down: all of them (1), or none (0, having waited for the one that was taken) */
static int lock_path(node_t **nd, uint64_t *nv, int top)
{
    int l = top;
    while (l >= 0 && vl_upgrade(&nd[l]->ctrl, nv[l])) l--;
    if (l < 0) return 1;
    for (int u = top; u > l; u--) vl_abort(&nd[u]->ctrl, nv[u]);
    vl_wait(&nd[l]->ctrl);
    return 0;
}

/* the old root (level h - 1) split: a new root on level h holds it and its new sibling (sep, s) */
static void grow_root(sp_t *t, unsigned h, node_t *root, sp_key_t sep, slot_t s)
{
    node_init(root, h, SP_KEY_MIN, SP_KEY_MAX);
    SP_WR(root->owner, t->id);
    node_insert_at(root, 0, SP_KEY_MIN, (slot_t){.kid = t->head[h - 1]}, t->kf);
    node_insert_at(root, 1, sep, s, t->kf);
    t->head[h] = root;
    SP_WR_REL(t->height, h + 1);
}

/*
 * The split path: the leaf nd[0] is full (nd, nv and h from the descent). Levels 0..W-1 split and level
 * W, the lowest with room, takes the last separator; if every level is full (W == h) the root splits as
 * well and a new level is made. Every node it changes is locked first, with the version the descent read
 * (lock_path). Returns 1 done, 0 something changed (descend again).
 */
static int put_split(sp_t *t, sp_key_t key, uint64_t val, node_t **nd, uint64_t *nv, unsigned h, pool_t *pool)
{
    unsigned W = 1;
    while (W < h && node_full(nd[W])) W++;
    if (W == h && h == SP_MAX_HEIGHT) {
        fprintf(stderr, "signpost: tree height would exceed SP_MAX_HEIGHT (%d)\n", (int)SP_MAX_HEIGHT);
        abort();
    }
    pool_fill(pool, W + (W == h));                    /* W splits (+ a new root) */

    int top = W == h ? (int)h - 1 : (int)W;
    if (!lock_path(nd, nv, top)) return 0;
    if (W == h && SP_RD_ACQ(t->height) != h) {        /* someone grew the tree after we read `h` */
        for (int u = top; u >= 0; u--) vl_abort(&nd[u]->ctrl, nv[u]);
        return 0;
    }

    /* levels 0..W-1 split; the entry carried up is (ik, is) */
    sp_key_t ik = key;
    slot_t   is = {.val = val};
    for (unsigned lv = 0; lv < W; lv++) {
        node_t  *n = nd[lv], *s = pool_take(pool);
        uint32_t at = node_lower_bound(t, n, ik), mid = split_point(n, at);
        split_into(t, n, s, mid);
        if (sp_key_lt(ik, s->lo)) node_insert_at(n, at, ik, is, t->kf);   /* (at <= mid: the left part is n's first mid) */
        else                      node_insert_at(s, at - mid, ik, is, t->kf);
        if (lv == 0) {
            hint_split_t ev = {.left = n, .right = s, .succ = s->next, .left_lo = n->lo, .right_lo = s->lo, .right_hi = s->hi};
            hint_on_split(&t->hint, &ev);
        }
        ik     = key_own(s->lo);              /* the separator one level up: its own copy */
        is.kid = s;
    }
    if (W < h) node_insert_at(nd[W], node_lower_bound(t, nd[W], ik), ik, is, t->kf);
    else       grow_root(t, h, pool_take(pool), ik, is);

    for (unsigned u = 0; u < pool->used; u++) vl_unlock(&pool->n[u]->ctrl);
    for (int u = top; u >= 0; u--) vl_unlock(&nd[u]->ctrl);
    return 1;
}

static __attribute__((noinline)) int put_impl(sp_t *t, sp_key_t key, uint64_t val, uint64_t *old)
{
    if (!sp_key_valid(key)) return -1;
    node_t  *nd[SP_MAX_HEIGHT];
    uint64_t nv[SP_MAX_HEIGHT];
    pool_t   pool;
    pool.count = pool.used = 0;

    /* through the hint: everything an in-leaf write needs is the leaf itself */
    hint_obs_t o;
    uint64_t   v = 0;
    node_t    *leaf = land(t, key, &v, &o);
    int        r;
    if (leaf) {
        r = leaf_put(t->kf, leaf, v, key, val, old);
        if (r >= 0) {
            land_done(t, SP_OP_PUT, key, &o, leaf);
            return r;
        }
        if (r == LEAF_RETRY) land_failed(&o);             /* the leaf changed under us */
    }

    for (;;) {
        unsigned h = descend(t, key, nd, nv);
        r = leaf_put(t->kf, nd[0], nv[0], key, val, old);
        if (r >= 0) {
            land_done(t, SP_OP_PUT, key, &o, nd[0]);      /* tells the model where the key really lives */
            break;
        }
        if (r == LEAF_FULL && put_split(t, key, val, nd, nv, h, &pool)) {
            land_done(t, SP_OP_PUT, key, &o, NULL);       /* the model learns of splits through on_split */
            r = 1;
            break;
        }
    }
    pool_release(&pool);
    return r;
}

/*
 * As get_fast: the model names the leaf and the write fits in it. Anything else (no candidate, a
 * changed leaf, a full one): SLOW_PATH, and put_impl does it all again (a split lands twice; one in
 * ~SP_CAP/2 inserts). put_impl's frame (descent stacks, node pool) stays out of the common case.
 */
static inline __attribute__((always_inline)) int put_fast(sp_t *t, const sp_kfn_t *kf, sp_key_t key, uint64_t val, uint64_t *old)
{
#if SP_FEAT_METER
    (void)t; (void)kf; (void)key; (void)val; (void)old;
    return SLOW_PATH;
#else
    if (!sp_key_valid(key)) return -1;
    uint64_t v;
    node_t  *n = land_leaf(t, key, &v);
    if (!n) return SLOW_PATH;
    int r = leaf_put(kf, n, v, key, val, old);
    if (r < 0) return SLOW_PATH;
    land_leaf_done(t, key, n);
    return r;
#endif
}

int sp_put_key(sp_t *t, sp_key_t key, uint64_t val, uint64_t *old)
{
    ebr_enter();
    int r = !t->kf ? put_fast(t, NULL, key, val, old) : put_fast(t, t->kf, key, val, old);   /* 8-byte keys: a copy without key_of */
    if (r == SLOW_PATH) r = put_impl(t, key, val, old);
    ebr_exit();
    return r;
}

int sp_put_u64(sp_t *t, uint64_t key, uint64_t val) { return sp_put_key(t, sp_key_from_u64(key), val, NULL); }

int sp_put(sp_t *t, const void *key, size_t len, uint64_t val, uint64_t *old)
{
    if (len < 1 || len > SP_KEY_MAX_LEN || !sp_key_ptr_ok(key) || (!t->kf && len != 8)) return -1;
    sp_key_t k = sp_key_from_bytes(key, len);
    SP_ASSERT(!t->kf || sp_key_eq(node_leaf_key(t->kf, k.h, val), k));   /* the record holds this key */
    return sp_put_key(t, k, val, old);
}
