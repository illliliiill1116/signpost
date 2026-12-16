/* del.c -- delete, and the unlinking of emptied or sparse leaves and of the nodes above them that lose their last child */
#include "tree/smo.h"
#include "tree/walk.h"

/*
 * When a delete leaves a leaf with few entries, the leaf gives them to its left neighbour and goes
 * (leaf_unlink): a leaf left with at most cap / MERGE_AT entries, if its neighbour then holds at most
 * cap - cap / MERGE_ROOM. Only every MERGE_EVERY-th count is tried (an empty leaf always), so a leaf whose
 * neighbour is too full costs a few descents, not one per delete. A merged leaf has room for cap / 4 more
 * keys before it splits, and the halves of a split hold cap / 2, far from a merge.
 */
enum { MERGE_AT = 8, MERGE_EVERY = 4, MERGE_ROOM = 4 };

static int merge_wanted(uint32_t remaining, uint32_t cap)
{
    return remaining == 0 || (remaining <= cap / MERGE_AT && remaining % MERGE_EVERY == 0);
}

/* locked n's range has grown (its hi moved up): its prefix may have to shrink (node.h) */
static void fences_widened(sp_t *t, node_t *n)
{
    if (!t->kf) return;
    unsigned common = (unsigned)sp_key_cpl(n->lo, n->hi);
    if (common >= n->pfx) return;
    if (n->level) node_inner_heads_at(n, common);
    else          node_leaf_heads_widen(n, common);
}

/* locked internal n: separator i becomes a copy of k */
static void set_sep(node_t *n, uint32_t i, sp_key_t k)
{
    sp_key_t old = node_ikeys(n)[i];
    sp_key_wr(node_ikeys(n)[i], key_own(k));
    SP_WR(node_iheads(n)[i], sp_key_head(k, n->pfx));
    key_retire(old);
}

/*
 * The leaf path[0] (path, versions and height from a descent) gives its entries, if it has any, to its left
 * neighbour on the leaf level and goes; so does every node above it that thereby loses its last child.
 * Returns 1 done, 0 not applicable (the tree's first leaf, more than cap / MERGE_AT entries, or no room in
 * the neighbour), -1 something changed (descend again).
 *
 * Call the leaf's ancestors X_l = path[l] (X_0 the leaf), and L_l the node left of X_l on level l. Let a be
 * the lowest level where X_{a-1} is not X_a's first child: below a, the X_l start where the leaf does
 * (dead_lo), and the L_l end there. The boundary between the two subtrees moves from dead_lo up to the
 * leaf's hi, on every level below a and in X_a's separator for X_{a-1}:
 *
 *     level a     X_a  [ ... | sep(L_2) | sep(X_2): dead_lo -> new_lo | ... ]
 *     level 2          [ L_2 ......... ) [ X_2 ....................... )    X_2.lo moves up
 *     level 1          [ ... L_1 ..... ) [ X_1 | ... )                     X_1 dies with its only child
 *     level 0          [ ...... L_0 .. ) [ X_0 ) [ ... )                   X_0, the leaf, dies
 *                                    dead_lo  new_lo (X_0's hi)
 *
 * The X_l whose only child dies go too (levels 0..top); L_l takes each one's range, hi and next. On the
 * levels above, up to a - 1, X_l's lo and L_l's hi move up to new_lo. No node is merged otherwise:
 * internal nodes go only when empty. The first node of each level (head) never goes and its lo never
 * moves: head[0], the one leaf that is a first child all the way up, stays (empty, or with a few entries).
 *
 * A node's lo moves only while its parent and its left neighbour are locked as well, so a descent or a
 * step right that validates them sees a child or a neighbour that starts at or below the key. A landing
 * compares the candidate's lo under the version it validates (walk.h, land_from). Every pointer to a node
 * that goes (its parent's entry, its left neighbour's next) is in a node locked here. hint.h, the
 * valid-start lemma.
 *
 * The 2a + 1 nodes are locked with the versions they were read under, all or nothing.
 */
static int leaf_unlink(sp_t *t, node_t **path, uint64_t *versions, unsigned height)
{
    node_t        *dead = path[0];
    const uint32_t cap  = node_leaf_cap(t->kf);
    sp_key_t       dead_lo  = sp_key_rd(dead->lo);
    uint32_t       dead_num = node_clamp_num(SP_RD(dead->num), t->kf);
    if (!vl_valid(&dead->ctrl, versions[0])) return -1;     /* dead_lo is dead's (its bytes may be read below) */
    if (dead_num > cap / MERGE_AT) return 0;                /* filled up again since the delete */

    /* up from the leaf: pos[l] = X_{l-1}'s entry in X_l, up to the first that is not 0 (level a) */
    uint32_t pos[SP_MAX_HEIGHT];
    unsigned top = 0, a;
    for (a = 1; a < height; a++) {
        node_t  *x = path[a];
        uint32_t p = node_route_opt(x, versions[a], dead_lo);
        if (p == SP_RESTART) return -1;
        uint32_t num = node_clamp_inum(SP_RD(x->num));
        if (SP_RD(node_kids(x)[p].kid) != path[a - 1] || !vl_valid(&x->ctrl, versions[a])) return -1;
        pos[a] = p;
        if (p > 0) break;
        if (top == a - 1 && num == 1) top = a;              /* its only child goes: it goes too */
    }
    if (a == height) return 0;                              /* a first child all the way up: head[0] */

    /* down the left side, hand-over-hand: L_{a-1} is X_a's child before X_{a-1}, L_{l-1} the last child of L_l */
    node_t  *left[SP_MAX_HEIGHT];
    uint64_t left_versions[SP_MAX_HEIGHT];
    node_t  *above = path[a];
    uint64_t above_version = versions[a];
    node_t  *n = SP_RD(node_kids(above)[pos[a] - 1].kid);
    for (unsigned l = a - 1;; l--) {
        if (!n || !vl_valid(&above->ctrl, above_version)) return -1;
        uint64_t v = vl_load(&n->ctrl);
        if (!vl_valid(&above->ctrl, above_version)) return -1;   /* n was above's child when v was taken */
        if (v & VL_WRITER) {
            vl_wait(&n->ctrl);
            return -1;
        }
        left[l]          = n;
        left_versions[l] = v;
        if (l == 0) break;
        uint32_t num = node_clamp_inum(SP_RD(n->num));
        above         = n;
        above_version = v;
        n             = num ? SP_RD(node_kids(n)[num - 1].kid) : NULL;
    }
    if (dead_num) {                                         /* its entries must fit */
        uint32_t left_num = node_clamp_num(SP_RD(left[0]->num), t->kf);
        if (!vl_valid(&left[0]->ctrl, left_versions[0])) return -1;
        if (left_num + dead_num > cap - cap / MERGE_ROOM) return 0;
    }

    vlock_t *locks[2 * SP_MAX_HEIGHT];
    uint64_t seen[2 * SP_MAX_HEIGHT];
    int      count = 0;
    for (unsigned l = 0; l <= a; l++) locks[count] = &path[l]->ctrl, seen[count++] = versions[l];
    for (unsigned l = 0; l < a; l++)  locks[count] = &left[l]->ctrl, seen[count++] = left_versions[l];
    if (!lock_nodes(locks, seen, count)) return -1;
    /* all as read: L_l is still X_l's left neighbour, and the shape is what was read */
    for (unsigned l = 0; l < a; l++) SP_ASSERT(left[l]->next == path[l] && left[l]->level == l && sp_key_eq(path[l]->lo, dead_lo));
    SP_ASSERT(dead->num == dead_num && node_kids(path[a])[pos[a]].kid == path[a - 1]);

    sp_key_t new_lo = dead->hi;                             /* the boundary at dead_lo moves up to here */
    if (dead_num) {
        node_leaf_settle(dead, t->kf);
        shift_entries(t, dead, left[0], 0, 0, dead_num, new_lo);
    }
    for (unsigned l = 0; l <= top; l++) {                   /* X_l goes: L_l takes its range */
        node_t  *x = path[l], *lf = left[l];
        sp_key_t old_hi = lf->hi;
        sp_key_wr(lf->hi, x->hi);                           /* (keys: tree/keys.h) x's hi moves to lf */
        sp_key_wr(x->hi, SP_KEY_MAX);                       /* no longer x's to free */
        key_retire(old_hi);
        fences_widened(t, lf);
        if (l) key_retire(node_ikeys(x)[0]);                /* its one separator, for X_{l-1} */
        SP_WR_REL(lf->next, x->next);
        SP_WR(x->level, SP_LEVEL_DEAD);
    }
    node_t *parent = path[top + 1];                         /* drops its entry for X_top */
    key_retire(node_ikeys(parent)[pos[top + 1]]);
    node_remove_at(parent, pos[top + 1], t->kf);
    for (unsigned l = top + 1; l < a; l++) {                /* X_l starts at new_lo now, and L_l ends there */
        node_t  *x = path[l], *lf = left[l];
        if (l > top + 1) set_sep(x, 0, new_lo);             /* its first child, X_{l-1}, moved up */
        SP_ASSERT(sp_key_eq(node_ikeys(x)[0], new_lo));
        sp_key_t old_lo = x->lo, old_hi = lf->hi;
        sp_key_wr(x->lo, key_own(new_lo));
        sp_key_wr(lf->hi, key_own(new_lo));
        key_retire(old_lo);
        key_retire(old_hi);
        fences_widened(t, lf);
    }
    if (a > top + 1) set_sep(path[a], pos[a], new_lo);

    hint_unlink_t ev = {.dead = dead, .left = left[0], .succ = dead->next, .dead_lo = dead->lo, .dead_hi = left[0]->hi};
    hint_on_unlink(&t->hint, &ev);
    __atomic_fetch_add(&t->unlinked, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&t->unlinked_inner, top, __ATOMIC_RELAXED);
    unlock_nodes(locks, count);
    for (unsigned l = 0; l <= top; l++) node_retire(path[l]);   /* after the unlock: its version has moved on before it can be reused */
    return 1;
}

/* key's leaf was left with few entries by a delete: unlink it, if it still qualifies (out of line: a delete
   with this inlined, a second descent and all, ran 5% slower) */
static __attribute__((noinline)) void leaf_merge(sp_t *t, sp_key_t key)
{
    node_t  *path[SP_MAX_HEIGHT];
    uint64_t versions[SP_MAX_HEIGHT];
    for (;;) {
        unsigned height = descend(t, key, path, versions);
        if (height == 1 || leaf_unlink(t, path, versions, height) >= 0) return;
    }
}

/* leaf_del: deleted, and the leaf is left with few entries (merge_wanted) */
enum { LEAF_SPARSE = 2 };

/* Delete key from leaf, read under v: 1 deleted (*old: its value), LEAF_SPARSE, 0 absent, or LEAF_RETRY. */
static int leaf_del(sp_t *t, node_t *leaf, uint64_t v, sp_key_t key, uint64_t *old)
{
    uint32_t num = node_clamp_num(SP_RD(leaf->num), t->kf);
    uint32_t pos = node_leaf_find_opt(leaf, v, num, key, t->kf);
    if (pos == SP_RESTART || !vl_valid(&leaf->ctrl, v)) return LEAF_RETRY;
    if (pos == num) return 0;
    if (!vl_upgrade(&leaf->ctrl, v)) {
        vl_wait(&leaf->ctrl);
        return LEAF_RETRY;
    }
    node_leaf_quiesce(leaf);
    if (old) *old = node_vals(leaf, t->kf)[pos].val;
    node_remove_at(leaf, pos, t->kf);                   /* pos is exact: the version is what we read */
    vl_unlock(&leaf->ctrl);
    return merge_wanted(num - 1, node_leaf_cap(t->kf)) ? LEAF_SPARSE : 1;
}

static int del_impl(sp_t *t, sp_key_t key, uint64_t *old)
{
    if (!sp_key_valid(key)) return -1;
    node_t  *path[SP_MAX_HEIGHT];
    uint64_t versions[SP_MAX_HEIGHT];
    int      r;

    /* through the hint if it can (the delete needs only the leaf), else a descent */
    hint_obs_t obs;
    uint64_t   v = 0;
    node_t    *leaf = land(t, key, &v, &obs);
    if (leaf && (r = leaf_del(t, leaf, v, key, old)) >= 0) {
        land_done(t, SP_OP_DEL, key, &obs, leaf);
    } else {
        if (leaf) land_failed(&obs);
        do {
            descend(t, key, path, versions);
            leaf = path[0];
        } while ((r = leaf_del(t, leaf, versions[0], key, old)) < 0);
        land_done(t, SP_OP_DEL, key, &obs, leaf);
    }
    if (r != LEAF_SPARSE) return r;
    leaf_merge(t, key);                                 /* the model hears of it through on_unlink */
    return 1;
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
    if (!key_arg_ok(t, key, len)) return -1;
    return sp_del_key(t, sp_key_from_bytes(key, len), old);
}
