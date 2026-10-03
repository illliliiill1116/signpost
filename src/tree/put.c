/* put.c -- insert / update, with splits and root growth */
#include <stdio.h>
#include <stdlib.h>
#include "tree/tree.h"
#include "tree/walk.h"

/*
 * Fast path: write into the leaf without a split.
 * Returns 1 inserted, 0 updated, -1 the leaf changed (retry), -2 the leaf is full.
 * With 8-byte keys the search is optimistic and the lock is taken with the version it ran under; with keys
 * in records the lock comes first, since telling two equal heads apart reads records, which is safe only
 * on a node known to be current (node.h), and the search is then exact.
 */
static inline __attribute__((always_inline)) int leaf_put(const sp_kfn_t *kf, node_t *leaf, uint64_t v, sp_key_t key, uint64_t val, uint64_t *old)
{
    uint32_t num, pos;
    int      found;
    if (!kf) {
        num = node_clamp_num(SP_RD(leaf->num), NULL);
        pos   = node_leaf_find_opt(leaf, v, num, key, NULL);   /* an update needs no more; an insert, its position */
        found = pos < num;
        if (!found) {
            node_prefetch_heads(leaf, 8, num);
            pos = node_leaf_lower_bound_opt(leaf, v, num, key, NULL);
        }
        if (!vl_valid(&leaf->ctrl, v)) return -1;
        if (!found && num >= SP_CAP) return -2;           /* (8-byte keys) */
        if (!vl_upgrade(&leaf->ctrl, v)) {
            vl_wait(&leaf->ctrl);
            return -1;
        }
        /* the version is what we read: `pos` and `found` are exact, nothing to search again */
    } else {
        /* an update: found optimistically, as by a get (records are read after validating), then locked
         * with that version, which makes it exact; holding the lock over a record miss is what serializes
         * updates of a hot leaf. An insert still searches under the lock. */
        num = node_clamp_num(SP_RD(leaf->num), kf);
        pos = node_leaf_find_opt(leaf, v, num, key, kf);
        if (pos == SP_RESTART) return -1;
        if (pos < num) {
            if (!vl_upgrade(&leaf->ctrl, v)) {
                vl_wait(&leaf->ctrl);
                return -1;
            }
            found = 1;
            goto write;
        }
        node_prefetch_heads(leaf, SP_REC_W, num);
        if (!vl_upgrade(&leaf->ctrl, v)) {
            vl_wait(&leaf->ctrl);
            return -1;
        }
        num   = leaf->num;
        pos   = node_leaf_lower_bound(leaf, key, kf);
        found = pos < num && node_hd(leaf, SP_REC_W, pos) == node_hkey(key, leaf->pfx, SP_REC_W) &&
                sp_key_eq(node_leaf_key(kf, key.h, node_vals(leaf, kf)[pos].val), key);
        if (!found && num >= SP_CAP_REC) {
            vl_abort(&leaf->ctrl, v);
            return -2;
        }
    }
write:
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
    } else
        node_insert_at(leaf, pos, key, (slot_t){.val = val}, kf);
    vl_unlock(&leaf->ctrl);
    return !found;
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

static __attribute__((noinline)) int put_impl(sp_t *t, sp_key_t key, uint64_t val, uint64_t *old)
{
    if (!sp_key_valid(key)) return -1;
    node_t  *nd[SP_MAX_HEIGHT];
    uint64_t nv[SP_MAX_HEIGHT];
    node_t  *pool[SP_MAX_HEIGHT + 1];      /* new nodes, allocated and locked before any tree lock is taken */
    unsigned npool = 0, used = 0;
    int      r;

    /* fast path through the hint: everything an in-leaf write needs is the leaf itself */
    hint_obs_t o;
    uint64_t   hv = 0;
    node_t    *hl = land(t, key, &hv, &o);
    if (hl) {
        r = leaf_put(t->kf, hl, hv, key, val, old);
        if (r >= 0) {
            land_done(t, SP_OP_PUT, key, &o, hl);
            return r;
        }
        if (r == -1) land_failed(&o);                     /* the leaf changed under us */
    }

    for (;;) {
        unsigned h = descend(t, key, nd, nv);
        o.above = h > 1 ? nd[1] : NULL;
        r = leaf_put(t->kf, nd[0], nv[0], key, val, old);
        if (r >= 0) {
            land_done(t, SP_OP_PUT, key, &o, nd[0]);                 /* tells the model where the key really lives */
            break;
        }
        if (r == -1) continue;

        /* ---- split path: the leaf is full ---- */
        unsigned W = 1;                                   /* lowest ancestor level with room */
        while (W < h && node_full(nd[W])) W++;
        if (W == h && h == SP_MAX_HEIGHT) {
            fprintf(stderr, "signpost: tree height would exceed SP_MAX_HEIGHT (%d)\n", (int)SP_MAX_HEIGHT);
            abort();
        }
        unsigned need = W + (W == h);                     /* W splits (+ a new root) */
        while (npool < need) {
            pool[npool] = node_alloc();
            vl_lock(&pool[npool]->ctrl);
            npool++;
        }

        /* lock levels top..0 with the versions we read; all or nothing */
        int top = W == h ? (int)h - 1 : (int)W;
        int l   = top;
        while (l >= 0 && vl_upgrade(&nd[l]->ctrl, nv[l])) l--;
        if (l >= 0) {
            for (int u = top; u > l; u--) vl_abort(&nd[u]->ctrl, nv[u]);
            vl_wait(&nd[l]->ctrl);
            continue;
        }
        if (W == h && SP_RD_ACQ(t->height) != h) {        /* someone grew the tree after we read `h` */
            for (int u = top; u >= 0; u--) vl_abort(&nd[u]->ctrl, nv[u]);
            continue;
        }

        /* levels 0..W-1 split; the entry carried up is (ik, is) */
        sp_key_t ik = key;
        slot_t   is = {.val = val};
        for (unsigned lv = 0; lv < W; lv++) {
            node_t  *n = nd[lv], *s = pool[used++];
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
        if (W < h) {
            node_insert_at(nd[W], node_lower_bound(t, nd[W], ik), ik, is, t->kf);
        } else {
            /* the old root split: new root level h holds the old root and its new sibling */
            node_t *root = pool[used++];
            node_init(root, h, SP_KEY_MIN, SP_KEY_MAX);
            SP_WR(root->owner, t->id);
            node_insert_at(root, 0, SP_KEY_MIN, (slot_t){.kid = t->head[h - 1]}, t->kf);
            node_insert_at(root, 1, ik, is, t->kf);
            t->head[h] = root;
            SP_WR_REL(t->height, h + 1);
        }
        for (unsigned u = 0; u < used; u++) vl_unlock(&pool[u]->ctrl);
        for (int u = top; u >= 0; u--) vl_unlock(&nd[u]->ctrl);
        land_done(t, SP_OP_PUT, key, &o, NULL);           /* the model learns of splits through on_split */
        r = 1;
        break;
    }
    for (unsigned u = used; u < npool; u++) {         /* allocated for a retry that did not need them */
        vl_unlock(&pool[u]->ctrl);
        node_release(pool[u]);
    }
    return r;
}

/*
 * As get_fast: the model names the leaf and the write fits in it. Anything else (no candidate, a
 * changed leaf, a full one): -3, and put_impl does it all again (a split lands twice; one in ~SP_CAP/2
 * inserts). put_impl's frame (descent stacks, node pool) stays out of the common case.
 */
static inline __attribute__((always_inline)) int put_fast(sp_t *t, const sp_kfn_t *kf, sp_key_t key, uint64_t val, uint64_t *old)
{
#if SP_FEAT_METER
    (void)t; (void)kf; (void)key; (void)val; (void)old;
    return -3;
#else
    if (!sp_key_valid(key)) return -1;
    uint64_t v;
    node_t  *n = land_leaf(t, key, &v);
    if (!n) return -3;
    int r = leaf_put(kf, n, v, key, val, old);
    if (r < 0) return -3;
    land_leaf_done(t, key, n);
    return r;
#endif
}

int sp_put_key(sp_t *t, sp_key_t key, uint64_t val, uint64_t *old)
{
    ebr_enter();
    int r = !t->kf ? put_fast(t, NULL, key, val, old) : put_fast(t, t->kf, key, val, old);   /* 8-byte keys: a copy without key_of */
    if (r == -3) r = put_impl(t, key, val, old);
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
