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
 *
 *     left half's last   "apple-pie"
 *     right half's first "apricot"         separator "apr": > "apple-pie", <= "apricot"
 */
static inline sp_key_t leaf_separator(sp_t *t, node_t *n, uint32_t mid)
{
    const slot_t *vals = node_vals(n, t->kf);
    if (!t->kf) return node_leaf_key(NULL, node_heads(n)[mid], vals[mid].val);
    sp_key_t last_left = node_record_key_(t->kf, vals[mid - 1].val), first_right = node_record_key_(t->kf, vals[mid].val);
    return sp_key_prefix(first_right, sp_key_cpl(last_left, first_right) + 1);
}

/*
 * Move the entries of the locked node n from mid on into the pre-locked private node `sibling` and link it
 * in as n's right neighbour. The caller adds (sibling->lo, sibling) one level up. The separator is copied
 * for sibling->lo and for n->hi; n's old hi moves to the sibling.
 *
 *     before    n [lo ............................................. hi)  -> next
 *     after     n [lo ........ sep)  -> sibling [sep ............. hi)  -> next
 *                  entries 0..mid-1              entries mid..num-1
 */
static inline void split_into(sp_t *t, node_t *n, node_t *sibling, uint32_t mid)
{
    sp_key_t sep = n->level ? node_ikeys(n)[mid] : leaf_separator(t, n, mid);
    node_init(sibling, n->level, key_own(sep), n->hi);
    SP_WR(sibling->owner, t->id);
    SP_WR(sibling->next, n->next);
    node_move_tail(n, sibling, mid, t->kf);
    sp_key_wr(n->hi, key_own(sep));
    if (!n->level && t->kf) {         /* each half's prefix (node.h): its fences share at least n's pfx bytes */
        unsigned pfx = n->pfx;
        unsigned left_common  = (unsigned)sp_key_cpl(n->lo, n->hi);
        unsigned right_common = (unsigned)sp_key_cpl(sibling->lo, sibling->hi);
        SP_WR(sibling->pfx, (uint16_t)pfx);                                  /* the heads it was given */
        if (node_leaf_wants_heads(sibling, right_common)) node_leaf_heads_at(sibling, t->kf, right_common);
        if (node_leaf_wants_heads(n, left_common))        node_leaf_heads_at(n, t->kf, left_common);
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

static void pool_fill(pool_t *pool, unsigned want)
{
    for (; pool->count < want; pool->count++) {
        pool->n[pool->count] = node_alloc();
        vl_lock(&pool->n[pool->count]->ctrl);
    }
}

static node_t *pool_take(pool_t *pool) { return pool->n[pool->used++]; }

/* the nodes a split did not take go back, unpublished */
static void pool_release(pool_t *pool)
{
    for (unsigned i = pool->used; i < pool->count; i++) {
        vl_unlock(&pool->n[i]->ctrl);
        node_release(pool->n[i]);
    }
}

/* lock path[top..0] with their versions, top down: all of them (1), or none (0, having waited for the one that was taken) */
static int lock_path(node_t **path, uint64_t *versions, int top)
{
    int level = top;
    while (level >= 0 && vl_upgrade(&path[level]->ctrl, versions[level])) level--;
    if (level < 0) return 1;
    for (int i = top; i > level; i--) vl_abort(&path[i]->ctrl, versions[i]);   /* unchanged: give them back as they were */
    vl_wait(&path[level]->ctrl);
    return 0;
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
 * Every node it changes is locked first, top down, with the version the descent read (lock_path): all or
 * nothing, so writers never wait on each other while holding a lock. Returns 1 done, 0 something changed
 * (descend again).
 */
static int put_split(sp_t *t, sp_key_t key, uint64_t val, node_t **path, uint64_t *versions, unsigned height, pool_t *pool)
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

/* a neighbour with fewer free slots than a leaf's capacity / SHIFT_ROOM is not worth a move */
enum { SHIFT_ROOM = 8 };

/*
 * The full leaf path[0] hands entries to a neighbour under the same parent path[1] instead of splitting:
 * half the neighbour's free slots, the right neighbour first. Random inserts then leave leaves about 83%
 * full instead of 69% (a threshold of cap / 16: 85%, but a fifth more moves and loads 8% slower). Returns 1 moved (the caller descends again and inserts), 0 no neighbour has room
 * (split), -1 something changed (descend again).
 *
 *     parent    [ ... | sep(leaf) | sep(right) | ... ]           the right neighbour's separator moves
 *     leaves    [ leaf: full ........ | moved ] -> [ right .... ]
 *     after     [ leaf ......... ] -> [ moved | right .... ]      leaf.hi = right.lo = sep(right) = new sep
 *
 * The left neighbour likewise takes the leaf's first entries (leaf.lo moves up). No node appears or goes.
 * A move right needs no word to the model: the neighbour now starts lower, which every stored pointer to
 * either leaf allows. A move left makes the leaf start higher, so the model hears of it (on_shift, as of
 * an unlink that gives up only part of a range). The three nodes are locked with the versions they were
 * read under, all or nothing, as leaf_unlink (del.c) does.
 */
static int leaf_shift(sp_t *t, node_t **path, uint64_t *versions)
{
    node_t        *leaf = path[0], *parent = path[1];
    const unsigned width = SP_LW(t->kf);
    const uint32_t cap   = node_leaf_cap(t->kf);
    sp_key_t       leaf_lo = sp_key_rd(leaf->lo);
    if (!vl_valid(&leaf->ctrl, versions[0])) return -1;    /* leaf_lo is leaf's (its bytes may be read below) */
    uint32_t pos = node_route_opt(parent, versions[1], leaf_lo);
    if (pos == SP_RESTART) return -1;
    uint32_t pnum = node_clamp_inum(SP_RD(parent->num));
    if (SP_RD(node_kids(parent)[pos].kid) != leaf || !vl_valid(&parent->ctrl, versions[1])) return -1;

    for (int right = 1; right >= 0; right--) {              /* the right neighbour first, then the left */
        if (right ? pos + 1 >= pnum : pos == 0) continue;   /* none under this parent */
        node_t  *nb = SP_RD(node_kids(parent)[right ? pos + 1 : pos - 1].kid);
        if (!nb || !vl_valid(&parent->ctrl, versions[1])) return -1;
        uint64_t nb_version = vl_load(&nb->ctrl);
        uint32_t nb_num     = SP_RD(nb->num);
        if ((nb_version & VL_WRITER) || !vl_valid(&nb->ctrl, nb_version) || cap - node_clamp_num(nb_num, t->kf) < cap / SHIFT_ROOM)
            continue;

        vlock_t *locks[3] = {&leaf->ctrl, &nb->ctrl, &parent->ctrl};
        uint64_t seen[3]  = {versions[0], nb_version, versions[1]};
        int locked = 0;
        while (locked < 3 && vl_upgrade(locks[locked], seen[locked])) locked++;
        if (locked < 3) {
            for (int i = 0; i < locked; i++) vl_abort(locks[i], seen[i]);
            vl_wait(locks[locked]);
            return -1;
        }
        /* all three as read: nb is still leaf's neighbour under parent */
        SP_ASSERT(right ? leaf->next == nb : nb->next == leaf);
        uint32_t room  = cap - nb->num, moved = room / 2;
        uint32_t first = right ? leaf->num - moved : 0;      /* leaf's entries [first, first + moved) go to nb */
        uint32_t sep_slot = right ? pos + 1 : pos;          /* the parent's separator that moves */
        node_t  *lower = right ? leaf : nb, *upper = right ? nb : leaf;   /* in key order */
        /* the new boundary: above lower's last key, no greater than upper's first */
        sp_key_t sep = key_own(leaf_separator(t, leaf, right ? first : moved));

        /* nb's entries and the moved ones, in key order: the moved ones before nb's (right) or after them (left) */
        uint64_t heads[SP_CAP_MAX], vals[SP_CAP_MAX];
        uint8_t  tags[SP_CAP_MAX];
        nb_num = nb->num;                                   /* (as read: nb is locked with that version) */
        uint32_t at_moved = right ? 0 : nb_num, at_nb = right ? moved : 0;
        if (t->kf) {
            /* nb's range grows up to the new boundary, so its prefix may have to shrink (node.h); the moved
               heads, which start at leaf's prefix, are taken back to nb's from leaf's lower fence. leaf's
               range only shrinks: it keeps its prefix. (No record is read.) */
            unsigned common = (unsigned)sp_key_cpl(right ? sep : nb->lo, right ? nb->hi : sep);
            unsigned p      = SP_MIN_(SP_MIN_(nb->pfx, common), leaf->pfx);
            if (nb->pfx > p) node_leaf_heads_widen(nb, p);   /* (before nb's fence moves: widen reads lo) */
        }
        node_leaf_take(nb, width, 0, nb_num, heads + at_nb, vals + at_nb, tags + at_nb);
        node_leaf_take(leaf, width, first, moved, heads + at_moved, vals + at_moved, tags + at_moved);
        if (t->kf && leaf->pfx > nb->pfx) {
            uint64_t shared = sp_key_head(leaf->lo, nb->pfx);   /* leaf->lo: still leaf's (fences move below) */
            for (uint32_t i = 0; i < moved; i++)
                heads[at_moved + i] = node_head_widen_(heads[at_moved + i], width, shared, leaf->pfx - nb->pfx);
        }
        node_leaf_set(nb, width, heads, vals, tags, nb_num + moved);
        if (right) {
            SP_WR(leaf->num, first);                        /* leaf keeps [0, first) */
        } else {                                            /* leaf keeps [moved, num): to the front */
            uint32_t kept = leaf->num - moved;
            node_leaf_take(leaf, width, moved, kept, heads, vals, tags);
            node_leaf_set(leaf, width, heads, vals, tags, kept);
        }

        /* keys (tree/keys.h): the boundary's three copies (lower.hi, upper.lo, the separator) are replaced */
        sp_key_t old_hi = lower->hi, old_lo = upper->lo, old_sep = node_ikeys(parent)[sep_slot];
        sp_key_wr(lower->hi, sep);
        sp_key_wr(upper->lo, key_own(sep));
        sp_key_wr(node_ikeys(parent)[sep_slot], key_own(sep));
        SP_WR(node_iheads(parent)[sep_slot], sp_key_head(sep, parent->pfx));
        key_retire(old_hi);
        key_retire(old_lo);
        key_retire(old_sep);
        if (!right) {                       /* leaf starts higher: stored pointers to it may no longer be valid starts */
            hint_shift_t ev = {.leaf = leaf, .left = nb, .old_lo = old_lo, .new_lo = leaf->lo};
            hint_on_shift(&t->hint, &ev);
        }
        if (t->kf) {                        /* as after a split: new heads where the old ones tie and the fences share more */
            for (int i = 0; i < 2; i++) {
                node_t  *n      = i ? nb : leaf;
                unsigned common = (unsigned)sp_key_cpl(n->lo, n->hi);
                if (node_leaf_wants_heads(n, common)) node_leaf_heads_at(n, t->kf, common);
            }
        }
        __atomic_fetch_add(&t->shifted, 1, __ATOMIC_RELAXED);
        for (int i = 0; i < 3; i++) vl_unlock(locks[i]);
        return 1;
    }
    return 0;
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
    if (len < 1 || len > SP_KEY_MAX_LEN || !sp_key_ptr_ok(key) || (!t->kf && len != 8)) return -1;
    sp_key_t k = sp_key_from_bytes(key, len);
    SP_ASSERT(!t->kf || sp_key_eq(node_leaf_key(t->kf, k.h, val), k));   /* the record holds this key */
    return sp_put_key(t, k, val, old);
}
