/* split.c -- the split path: a full leaf splits, and the levels above it as far as they are full; root growth */
#include <stdio.h>
#include <stdlib.h>
#include "tree/smo.h"

/*
 * Move the entries of the locked node n from mid on into the pre-locked private node `sibling` and link it
 * in as n's right neighbour. The caller adds (sibling->lo, sibling) one level up. The separator is copied
 * for sibling->lo and for n->hi; n's old hi moves to the sibling.
 *
 *     before    n [lo ............................................. hi)  -> next
 *     after     n [lo ........ sep)  -> sibling [sep ............. hi)  -> next
 *                  entries 0..mid-1              entries mid..num-1
 */
static void split_into(sp_t *t, node_t *n, node_t *sibling, uint32_t mid)
{
    sp_key_t sep = n->level ? node_ikeys(n)[mid] : leaf_separator(t, n, mid);
    node_init(sibling, n->level, key_own(sep), n->hi);
    SP_WR(sibling->owner, t->id);
    SP_WR(sibling->next, n->next);
    node_move_tail(n, sibling, mid, t->kf);
    sp_key_wr(n->hi, key_own(sep));
    if (!n->level && t->kf) {         /* each half's prefix (node.h): its fences share at least n's pfx bytes */
        SP_WR(sibling->pfx, n->pfx);  /* the heads it was given */
        node_leaf_heads_update(sibling, t->kf);
        node_leaf_heads_update(n, t->kf);
    } else if (n->level && t->kf) {   /* an internal node's heads start at its fences' common prefix (layout.h) */
        node_inner_heads_at(n, (unsigned)sp_key_cpl(n->lo, n->hi));
        node_inner_heads_at(sibling, (unsigned)sp_key_cpl(sibling->lo, sibling->hi));
    }
    SP_WR_REL(n->next, sibling);      /* the sibling is fully built; a reader finding it sees it locked */
}

/*
 * Where a full node splits, given that the new entry goes at `at`: at the median, except at the right end
 * of a level when the entry goes after every other (keys that arrive in order: timestamps, counters). Then
 * n keeps 90% (some room for keys that arrive a little late) and the new node, the level's last, takes the
 * rest: a median split there would leave every node behind half full. Only the last node of a level splits
 * so, so at most one node per level is below half full, and SP_MAX_HEIGHT's bound holds.
 */
static uint32_t split_point(const node_t *n, uint32_t at)
{
    return at == n->num && !n->next ? n->num - n->num / 10 : n->num / 2;
}

/* where key goes in the locked node n */
static uint32_t node_lower_bound(sp_t *t, node_t *n, sp_key_t key)
{
    return n->level ? node_inner_lower_bound(n, key) : node_leaf_lower_bound(n, key, t->kf);
}

static int node_full(node_t *n) { return SP_RD(n->num) >= SP_ICAP; }   /* internal nodes (the split path asks for nothing else) */

static void pool_fill(pool_t *pool, unsigned want)
{
    for (; pool->count < want; pool->count++) {
        pool->n[pool->count] = node_alloc();
        vl_lock(&pool->n[pool->count]->ctrl);
    }
}

static node_t *pool_take(pool_t *pool) { return pool->n[pool->used++]; }

void pool_release(pool_t *pool)
{
    for (unsigned i = pool->used; i < pool->count; i++) {
        vl_unlock(&pool->n[i]->ctrl);
        node_release(pool->n[i]);
    }
}

/* the old root (level height - 1) split: a new root on level `height` holds it and its new sibling (sep, sibling) */
static void grow_root(sp_t *t, unsigned height, node_t *root, sp_key_t sep, slot_t sibling)
{
    node_init(root, height, SP_KEY_MIN, SP_KEY_MAX);
    SP_WR(root->owner, t->id);
    node_insert_at(root, 0, SP_KEY_MIN, (slot_t){.kid = t->head[height - 1]}, t->kf);
    node_insert_at(root, 1, sep, sibling, t->kf);
    t->head[height] = root;
    SP_WR_REL(t->height, height + 1);
}

/*
 * The split path: the leaf path[0] is full (path, versions and height from the descent). Levels
 * 0..room_level-1 split and room_level, the lowest level with room, takes the last separator; if every
 * level is full (room_level == height) the root splits as well and a new level is made.
 *
 *     level 2   [        A        ]  room for one more: takes (sep1, B')  <- room_level = 2
 *     level 1   [   B: full   ] -> [ B' ]   split; (sep1, B') goes up
 *     level 0   [ C: full ] -> [ C' ]       split; the key goes into C or C'; (sep0, C') goes up to B or B'
 *
 * Every node it changes is locked first, top down, with the version the descent read (lock_path).
 */
int put_split(sp_t *t, sp_key_t key, uint64_t val, node_t **path, uint64_t *versions, unsigned height, pool_t *pool)
{
    unsigned room_level = 1;
    while (room_level < height && node_full(path[room_level])) room_level++;
    int new_root = room_level == height;
    if (new_root && height == SP_MAX_HEIGHT) {
        fprintf(stderr, "signpost: tree height would exceed SP_MAX_HEIGHT (%d)\n", (int)SP_MAX_HEIGHT);
        abort();
    }
    pool_fill(pool, room_level + new_root);           /* one node per split level (+ a new root) */

    int top = new_root ? (int)height - 1 : (int)room_level;
    if (!lock_path(path, versions, top)) return 0;
    if (new_root && SP_RD_ACQ(t->height) != height) { /* someone grew the tree after we read `height` */
        for (int i = top; i >= 0; i--) vl_abort(&path[i]->ctrl, versions[i]);
        return 0;
    }

    /* levels 0..room_level-1 split; the entry carried up is (sep, sep_slot), first the key itself */
    sp_key_t sep      = key;
    slot_t   sep_slot = {.val = val};
    for (unsigned level = 0; level < room_level; level++) {
        node_t  *n = path[level], *sibling = pool_take(pool);
        if (level == 0) node_leaf_settle(n, t->kf);       /* the halves are of its keys in order */
        uint32_t at = node_lower_bound(t, n, sep), mid = split_point(n, at);
        split_into(t, n, sibling, mid);
        if (sp_key_lt(sep, sibling->lo)) node_insert_at(n, at, sep, sep_slot, t->kf);   /* (at <= mid: the left part is n's first mid) */
        else                             node_insert_at(sibling, at - mid, sep, sep_slot, t->kf);
        if (level == 0) {
            hint_split_t ev = {.left = n, .right = sibling, .succ = sibling->next,
                               .left_lo = n->lo, .right_lo = sibling->lo, .right_hi = sibling->hi};
            hint_on_split(&t->hint, &ev);
        }
        sep          = key_own(sibling->lo);  /* the separator one level up: its own copy */
        sep_slot.kid = sibling;
    }
    if (!new_root) node_insert_at(path[room_level], node_lower_bound(t, path[room_level], sep), sep, sep_slot, t->kf);
    else           grow_root(t, height, pool_take(pool), sep, sep_slot);

    for (unsigned i = 0; i < pool->used; i++) vl_unlock(&pool->n[i]->ctrl);
    for (int i = top; i >= 0; i--) vl_unlock(&path[i]->ctrl);
    return 1;
}
