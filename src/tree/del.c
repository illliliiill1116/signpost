/* del.c -- delete, and unlinking of emptied leaves */
#include <stdio.h>
#include <stdlib.h>
#include "tree/tree.h"
#include "tree/walk.h"

#if SP_FEAT_UNLINK
/*
 * Delete the only entry of leaf nd[0] and unlink the leaf. nd[1] is its parent.
 * Returns 1 done, 0 not applicable (no left sibling under this parent: use the
 * plain path), -1 something changed (retry from the descent).
 */
static int leaf_unlink(sp_t *t, node_t **nd, uint64_t *nv, uint64_t *old)
{
    node_t  *N = nd[0], *P = nd[1];
    sp_key_t nlo = sp_key_rd(N->lo);
    if (!vl_valid(&N->ctrl, nv[0])) return -1;          /* nlo is N's (its bytes may be read below) */
    uint32_t idx = node_route_opt(P, nv[1], nlo);       /* P's entry for N, if P is still current */
    if (idx == SP_RESTART) return -1;
    if (idx == 0) return 0;
    SP_TOUCH(&node_kids(P)[idx - 1], 2 * sizeof(slot_t));
    node_t *L  = SP_RD(node_kids(P)[idx - 1].kid);
    node_t *Nk = SP_RD(node_kids(P)[idx].kid);
    if (!vl_valid(&P->ctrl, nv[1]) || Nk != N) return -1;   /* L is a real node from here on */
    uint64_t lv = vl_load(&L->ctrl);
    if (lv & VL_WRITER) {
        vl_wait(&L->ctrl);
        return -1;
    }

    /* P unchanged since nv[1] and L unchanged since lv: L is still N's left sibling under P */
    vlock_t *lk[3] = {&N->ctrl, &L->ctrl, &P->ctrl};
    uint64_t vs[3] = {nv[0], lv, nv[1]};
    int i = 0;
    while (i < 3 && vl_upgrade(lk[i], vs[i])) i++;
    if (i < 3) {
        for (int u = 0; u < i; u++) vl_abort(lk[u], vs[u]);
        vl_wait(lk[i]);
        return -1;
    }
    SP_ASSERT(L->next == N && sp_key_eq(L->hi, N->lo) && N->num == 1);
    SP_ASSERT(sp_key_eq(node_ikeys(P)[idx], N->lo) && node_kids(P)[idx].kid == N);

    /* keys (tree/keys.h): P's separator for N and L's old hi go; N's hi moves to L */
    sp_key_t old_hi = L->hi, nhi = N->hi;
    if (old) *old = node_vals(N, t->kf)[0].val;
    node_remove_at(N, 0, t->kf);
    key_retire(node_ikeys(P)[idx]);
    node_remove_at(P, idx, t->kf);
    sp_key_wr(L->hi, nhi);
    if (t->kf) {                            /* L's range widened: its prefix can only shrink (node.h) */
        unsigned p = (unsigned)sp_key_cpl(L->lo, nhi);
        if (p < L->pfx) node_leaf_heads_widen(L, p);
    }
    sp_key_wr(N->hi, SP_KEY_MAX);           /* no longer N's to free */
    key_retire(old_hi);
    SP_WR_REL(L->next, N->next);
    SP_WR(N->level, SP_LEVEL_DEAD);
    hint_unlink_t ev = {.dead = N, .left = L, .succ = N->next, .dead_lo = N->lo, .dead_hi = nhi};
    hint_on_unlink(&t->hint, &ev);
    __atomic_fetch_add(&t->unlinked, 1, __ATOMIC_RELAXED);
    vl_unlock(lk[0]);
    vl_unlock(lk[1]);
    vl_unlock(lk[2]);
    node_retire(N);                         /* after the unlock: its version has moved on before it can be reused */
    return 1;
}
#endif

static int del_impl(sp_t *t, sp_key_t key, uint64_t *old)
{
    if (!sp_key_valid(key)) return -1;
    node_t  *nd[SP_MAX_HEIGHT];
    uint64_t nv[SP_MAX_HEIGHT];

    /* through the hint: an absent key, or a delete that leaves the leaf non-empty, needs only the leaf */
    hint_obs_t o;
    uint64_t   hv = 0;
    node_t    *hl = land(t, key, &hv, &o);
    {
        if (hl) {
            uint32_t num   = node_clamp_num(SP_RD(hl->num), t->kf);
            int      found;
            uint32_t pos   = leaf_find_opt(t, hl, hv, num, key, &found);
            if (pos != SP_RESTART && vl_valid(&hl->ctrl, hv)) {
                if (!found) {
                    land_done(t, SP_OP_DEL, key, &o, hl);
                    return 0;
                }
                if ((!SP_FEAT_UNLINK || num > 1) && vl_upgrade(&hl->ctrl, hv)) {
                    if (old) *old = node_vals(hl, t->kf)[pos].val;
                    node_remove_at(hl, pos, t->kf);
                    vl_unlock(&hl->ctrl);
                    land_done(t, SP_OP_DEL, key, &o, hl);
                    return 1;
                }
            }
            land_failed(&o);                              /* fall back to the descent below */
        }
    }

    for (;;) {
        unsigned h = descend(t, key, nd, nv);
        o.above = h > 1 ? nd[1] : NULL;
        node_t  *leaf  = nd[0];
        uint32_t num   = node_clamp_num(SP_RD(leaf->num), t->kf);
        int      found;
        uint32_t pos   = leaf_find_opt(t, leaf, nv[0], num, key, &found);
        if (pos == SP_RESTART || !vl_valid(&leaf->ctrl, nv[0])) continue;
        if (!found) {
            land_done(t, SP_OP_DEL, key, &o, leaf);
            return 0;
        }
#if SP_FEAT_UNLINK
        if (num == 1 && h > 1) {
            int r = leaf_unlink(t, nd, nv, old);
            if (r > 0) {
                land_done(t, SP_OP_DEL, key, &o, NULL);       /* the model learns of unlinks through on_unlink */
                return 1;
            }
            if (r < 0) continue;
        }
#else
        (void)h;
#endif
        if (!vl_upgrade(&leaf->ctrl, nv[0])) {
            vl_wait(&leaf->ctrl);
            continue;
        }
        if (old) *old = node_vals(leaf, t->kf)[pos].val;
        node_remove_at(leaf, pos, t->kf);   /* pos is exact: the version is what we read */
        vl_unlock(&leaf->ctrl);
        land_done(t, SP_OP_DEL, key, &o, leaf);
        return 1;
    }
}

int sp_del_key(sp_t *t, sp_key_t key, uint64_t *old)
{
    ebr_enter();
    int r = del_impl(t, key, old);
    ebr_exit();
    return r;
}

int sp_del_u64(sp_t *t, uint64_t key) { return sp_del_key(t, sp_key_from_u64(key), NULL); }

int sp_del(sp_t *t, const void *key, size_t len, uint64_t *old)
{
    if (len < 1 || len > SP_KEY_MAX_LEN || !sp_key_ptr_ok(key) || (!t->kf && len != 8)) return -1;
    return sp_del_key(t, sp_key_from_bytes(key, len), old);
}
