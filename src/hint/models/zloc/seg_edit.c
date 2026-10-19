/*
 * seg_edit.c -- the changes events make to a segment (seg.h): a slot inserted for a split, slots redirected
 * for an unlink or a shift, slot 0's leaf. events.c calls them under the tree's locks, so each is bounded,
 * allocates nothing and never waits: a busy segment, or a change it has no room for, marks it stale instead.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

static int seg_trylock(zloc_seg_t *seg)
{
    uint32_t zero = 0;
    if (SP_RD(seg->lock)) return 0;
    return __atomic_compare_exchange_n(&seg->lock, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void seg_unlock(zloc_seg_t *seg) { __atomic_store_n(&seg->lock, 0, __ATOMIC_RELEASE); }

/* the bottom slot of the last route key <= key (the lock is held: nothing moves) */
static uint32_t seg_slot(const zloc_seg_t *seg, sp_key_t key)
{
    uint64_t node = 0;
    for (unsigned k = seg->levels - 1;; k--) {
        uint32_t at   = seg->first_node[k] + (uint32_t)node;
        uint32_t used = zloc_seg_used(seg, k, node);
        uint64_t kh   = sp_key_head(key, seg->pfx[at]);
        uint32_t c = 0;
        for (uint32_t i = 0; i < used; i++) {               /* the slow path: one by one */
            uint64_t h = seg->heads[at][i];
            if (h > kh || (h == kh && !sp_key_le(zloc_seg_entry_key(seg, k, node * ZLOC_SEG_F + i), key))) break;
            c++;
        }
        uint64_t entry = node * ZLOC_SEG_F + (c ? c - 1 : 0);
        if (!k) return (uint32_t)entry;
        node = entry;
    }
}

/*
 * Leaf `left` gave the keys from `lo` on to `right` (a split; a shift's second half): the slot after left's gets
 * (lo, right). Not when left's slot is not where lo falls (the segment is stale), the node is full, or the
 * arena is: then the segment is marked stale and the keys walk one step right from left until feedback fits
 * the bucket again. 1 if inserted.
 */
int zloc_seg_insert(zloc_seg_t *seg, node_t *left, node_t *right, sp_key_t lo)
{
    if (!seg_trylock(seg)) { SP_WR(seg->stale, 1); return 0; }
    uint32_t slot = seg_slot(seg, lo), j = slot / ZLOC_SEG_F, i = slot % ZLOC_SEG_F, used = seg->count[j];
    size_t   len  = sp_key_len(lo);
    int      done = 0;
    if (seg->leaf[slot] != node_number(left)) {
        SP_WR(seg->stale, 1);                               /* (a slot of a dead leaf, or one we missed: refit) */
    } else if (sp_key_eq(zloc_seg_key(seg, slot), lo)) {
        SP_WR(seg->leaf[slot], node_number(right));          /* (left starts there no more: the route key is right's) */
        done = 1;
    } else if (used == ZLOC_SEG_F || seg->arena_used + len > seg->arena_cap) {
        SP_WR(seg->stale, 1);
    } else {
        uint32_t at = seg->first_node[0] + j, off = seg->arena_used;
        sp_key_bytes(lo, 0, seg->arena + off, len);         /* bytes no reader can reach yet */
        seg->arena_used += (uint32_t)len;
        uint32_t version = seg->version;
        __atomic_store_n(&seg->version, version + 1, __ATOMIC_RELAXED);   /* odd: slots move */
        VL_FENCE(__ATOMIC_RELEASE);                         /* ... before any of them does */
        for (uint32_t m = used; m > i + 1; m--) {           /* slots i+1 .. used-1 one to the right */
            uint32_t from = j * ZLOC_SEG_F + m - 1;
            SP_WR(seg->heads[at][m], SP_RD(seg->heads[at][m - 1]));
            SP_WR(seg->leaf[from + 1], SP_RD(seg->leaf[from]));
            SP_WR(seg->key_len[from + 1], SP_RD(seg->key_len[from]));
            SP_WR_REL(seg->key_off[from + 1], SP_RD(seg->key_off[from]));
        }
        uint32_t to = j * ZLOC_SEG_F + i + 1;
        SP_WR(seg->heads[at][i + 1], sp_key_head(lo, seg->pfx[at]));
        SP_WR(seg->leaf[to], node_number(right));
        SP_WR(seg->key_len[to], (uint8_t)len);
        SP_WR_REL(seg->key_off[to], off);                   /* its bytes are written: a reader of the offset sees them */
        SP_WR(seg->count[j], (uint8_t)(used + 1));
        __atomic_store_n(&seg->version, version + 2, __ATOMIC_RELEASE);
        done = 1;
    }
    seg_unlock(seg);
    return done;
}

/*
 * The keys [lo, hi) that leaf `from` held are `to`'s now (an unlink: the dead leaf's range goes to its left
 * neighbour; a shift's first half): every slot in it that names `from` (more than one may, after earlier
 * redirects) names `to`. A word each: either leaf read by a landing meanwhile is a valid start. At most
 * SP_ZLOC_SET_CAP slots (the tree's locks are held); past that, the segment is stale.
 */
void zloc_seg_redirect(zloc_seg_t *seg, node_t *from, node_t *to, sp_key_t lo, sp_key_t hi)
{
    if (!seg_trylock(seg)) { SP_WR(seg->stale, 1); return; }
    uint32_t was = node_number(from), now = node_number(to), slot = seg_slot(seg, lo);
    for (unsigned visited = 0;; visited++) {
        if (visited == SP_ZLOC_SET_CAP) { SP_WR(seg->stale, 1); break; }
        if (seg->leaf[slot] == was) SP_WR(seg->leaf[slot], now);
        uint32_t j = slot / ZLOC_SEG_F;
        if (++slot % ZLOC_SEG_F == seg->count[j]) slot = (j + 1) * ZLOC_SEG_F;   /* past a node's used slots: the next node */
        if (slot >= seg->slots || !sp_key_lt(zloc_seg_key(seg, slot), hi)) break;
    }
    seg_unlock(seg);
}

/* the bucket's start is held by leaf number `owner` now (a split or an unlink moved a range over it): slot 0 */
void zloc_seg_hold(zloc_seg_t *seg, uint32_t owner)
{
    if (!seg_trylock(seg)) { SP_WR(seg->stale, 1); return; }
    SP_WR(seg->leaf[0], owner);
    seg_unlock(seg);
}
