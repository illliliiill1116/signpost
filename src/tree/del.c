/* del.c -- delete, and unlinking of emptied leaves */
#include <stdio.h>
#include <stdlib.h>
#include "tree/tree.h"
#include "tree/walk.h"

/*
 * Delete the only entry of leaf path[0] and unlink the leaf; path[1] is its parent.
 * Returns 1 done, 0 not applicable (no left sibling under this parent: use the
 * plain path), -1 something changed (retry from the descent).
 *
 *     parent    [ ... | sep(left) | sep(dead) | ... ]       the separator for dead goes
 *                        |             |
 *     leaves    ... -> [ left ] ---> [ dead ] ---> [ succ ]
 *                after: [ left .................. ] ---> [ succ ]   left takes dead's range (hi, next)
 *
 * Only a leaf with a left sibling under the SAME parent is unlinked, so separators above the leaf level
 * stay exact (tree.h). The three nodes are locked with the versions they were read under, all or nothing.
 */
static int leaf_unlink(sp_t *t, node_t **path, uint64_t *versions, uint64_t *old)
{
    node_t  *dead = path[0], *parent = path[1];
    sp_key_t dead_lo = sp_key_rd(dead->lo);
    if (!vl_valid(&dead->ctrl, versions[0])) return -1;     /* dead_lo is dead's (its bytes may be read below) */
    uint32_t pos = node_route_opt(parent, versions[1], dead_lo);   /* the parent's entry for dead, if still current */
    if (pos == SP_RESTART) return -1;
    if (pos == 0) return 0;                                 /* the parent's first child: it stays */
    SP_TOUCH(&node_kids(parent)[pos - 1], 2 * sizeof(slot_t));
    node_t *left   = SP_RD(node_kids(parent)[pos - 1].kid);
    node_t *routed = SP_RD(node_kids(parent)[pos].kid);
    if (!vl_valid(&parent->ctrl, versions[1]) || routed != dead) return -1;   /* left is a real node from here on */
    uint64_t left_version = vl_load(&left->ctrl);
    if (left_version & VL_WRITER) {
        vl_wait(&left->ctrl);
        return -1;
    }

    /* the parent unchanged since versions[1] and left unchanged since left_version: left is still dead's left sibling */
    vlock_t *locks[3] = {&dead->ctrl, &left->ctrl, &parent->ctrl};
    uint64_t seen[3]  = {versions[0], left_version, versions[1]};
    int locked = 0;
    while (locked < 3 && vl_upgrade(locks[locked], seen[locked])) locked++;
    if (locked < 3) {
        for (int i = 0; i < locked; i++) vl_abort(locks[i], seen[i]);
        vl_wait(locks[locked]);
        return -1;
    }
    SP_ASSERT(left->next == dead && sp_key_eq(left->hi, dead->lo) && dead->num == 1);
    SP_ASSERT(sp_key_eq(node_ikeys(parent)[pos], dead->lo) && node_kids(parent)[pos].kid == dead);

    /* keys (tree/keys.h): the parent's separator for dead and left's old hi go; dead's hi moves to left */
    sp_key_t left_old_hi = left->hi, dead_hi = dead->hi;
    if (old) *old = node_vals(dead, t->kf)[0].val;
    node_remove_at(dead, 0, t->kf);
    key_retire(node_ikeys(parent)[pos]);
    node_remove_at(parent, pos, t->kf);
    sp_key_wr(left->hi, dead_hi);
    if (t->kf) {                            /* left's range widened: its prefix can only shrink (node.h) */
        unsigned common = (unsigned)sp_key_cpl(left->lo, dead_hi);
        if (common < left->pfx) node_leaf_heads_widen(left, common);
    }
    sp_key_wr(dead->hi, SP_KEY_MAX);        /* no longer dead's to free */
    key_retire(left_old_hi);
    SP_WR_REL(left->next, dead->next);
    SP_WR(dead->level, SP_LEVEL_DEAD);
    hint_unlink_t ev = {.dead = dead, .left = left, .succ = dead->next, .dead_lo = dead->lo, .dead_hi = dead_hi};
    hint_on_unlink(&t->hint, &ev);
    __atomic_fetch_add(&t->unlinked, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 3; i++) vl_unlock(locks[i]);
    node_retire(dead);                      /* after the unlock: its version has moved on before it can be reused */
    return 1;
}

/* leaf_del: the key is the leaf's last, and the caller would rather unlink the leaf than leave it empty */
enum { LEAF_LAST = -2 };

/*
 * Delete key from leaf, read under v: 1 deleted (*old: its value), 0 absent, LEAF_RETRY, or LEAF_LAST
 * unless may_empty.
 */
static int leaf_del(sp_t *t, node_t *leaf, uint64_t v, sp_key_t key, uint64_t *old, int may_empty)
{
    uint32_t num = node_clamp_num(SP_RD(leaf->num), t->kf);
    uint32_t pos = node_leaf_find_opt(leaf, v, num, key, t->kf);
    if (pos == SP_RESTART || !vl_valid(&leaf->ctrl, v)) return LEAF_RETRY;
    if (pos == num) return 0;
    if (num == 1 && !may_empty) return LEAF_LAST;
    if (!vl_upgrade(&leaf->ctrl, v)) {
        vl_wait(&leaf->ctrl);
        return LEAF_RETRY;
    }
    if (old) *old = node_vals(leaf, t->kf)[pos].val;
    node_remove_at(leaf, pos, t->kf);                   /* pos is exact: the version is what we read */
    vl_unlock(&leaf->ctrl);
    return 1;
}

static int del_impl(sp_t *t, sp_key_t key, uint64_t *old)
{
    if (!sp_key_valid(key)) return -1;
    node_t  *path[SP_MAX_HEIGHT];
    uint64_t versions[SP_MAX_HEIGHT];

    /* through the hint: an absent key, or a delete that leaves the leaf non-empty, needs only the leaf */
    hint_obs_t obs;
    uint64_t   v = 0;
    node_t    *leaf = land(t, key, &v, &obs);
    if (leaf) {
        int r = leaf_del(t, leaf, v, key, old, 0);    /* the last key: the descent below, which may unlink the leaf */
        if (r >= 0) {
            land_done(t, SP_OP_DEL, key, &obs, leaf);
            return r;
        }
        land_failed(&obs);
    }

    for (;;) {
        unsigned height = descend(t, key, path, versions);
        leaf = path[0];
        int r = leaf_del(t, leaf, versions[0], key, old, height == 1);
        if (r == LEAF_LAST) {                           /* unlink the leaf, if it has a left sibling under its parent */
            r = leaf_unlink(t, path, versions, old);
            if (r > 0)       leaf = NULL;               /* the model learns of unlinks through on_unlink */
            else if (r == 0) r = leaf_del(t, leaf, versions[0], key, old, 1);   /* it has none: it stays, empty */
        }
        if (r < 0) continue;
        land_done(t, SP_OP_DEL, key, &obs, leaf);
        return r;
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
