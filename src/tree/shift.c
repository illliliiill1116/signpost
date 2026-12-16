/*
 * shift.c -- a full leaf hands entries to a neighbour under the same parent instead of splitting: half
 * the neighbour's free slots, the right neighbour first. Random inserts then leave leaves about 83% full
 * instead of 69% (a threshold of cap / 16: 85%, but a fifth more moves and loads 8% slower).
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
#include "tree/smo.h"

/* a neighbour with fewer free slots than a leaf's capacity / SHIFT_ROOM is not worth a move */
enum { SHIFT_ROOM = 8 };

/*
 * Locked: leaf's entries [first, first + moved) go to nb, its neighbour on the side `right`, in key order
 * with nb's own (before them if right, after them if left), and leaf keeps the rest from its slot 0. In a
 * tree with key_of, nb's range grows up to the new boundary sep, so its prefix may have to shrink
 * (node.h); the moved heads, which start at leaf's prefix, are taken back to nb's from leaf's lower fence.
 * leaf's range only shrinks: it keeps its prefix. No record is read. Before the fences move: the heads
 * are widened from them. leaf is settled; nb keeps its tail (node.h), which the entries moved up to a left
 * neighbour join. A merge (del.c) moves all of a leaf's entries to its left neighbour this way.
 */
void shift_entries(sp_t *t, node_t *leaf, node_t *nb, int right, uint32_t first, uint32_t moved, sp_key_t sep)
{
    const unsigned width = SP_LW(t->kf);
    uint64_t heads[SP_CAP_MAX], vals[SP_CAP_MAX];
    uint8_t  tags[SP_CAP_MAX];
    uint32_t nb_num   = nb->num, nb_sorted = nb->sorted;
    uint32_t at_moved = right ? 0 : nb_num, at_nb = right ? moved : 0;   /* where each part goes in the arrays */
    if (t->kf) {
        unsigned common = (unsigned)sp_key_cpl(right ? sep : nb->lo, right ? nb->hi : sep);
        unsigned p      = SP_MIN_(SP_MIN_(nb->pfx, common), leaf->pfx);
        if (nb->pfx > p) node_leaf_heads_widen(nb, p);   /* (reads nb's lo) */
    }
    node_leaf_take(nb, width, 0, nb_num, heads + at_nb, vals + at_nb, tags + at_nb);
    node_leaf_take(leaf, width, first, moved, heads + at_moved, vals + at_moved, tags + at_moved);
    if (t->kf && leaf->pfx > nb->pfx) {
        uint64_t shared = sp_key_head(leaf->lo, nb->pfx);
        for (uint32_t i = 0; i < moved; i++)
            heads[at_moved + i] = node_head_widen_(heads[at_moved + i], width, shared, leaf->pfx - nb->pfx);
    }
    /* nb's sorted entries: the moved ones before them; or after them, unless nb's tail lies between */
    node_leaf_set(nb, width, heads, vals, tags, nb_num + moved, right || nb_sorted == nb_num ? nb_sorted + moved : nb_sorted);
    if (right) {
        SP_WR(leaf->sorted, first);                     /* leaf keeps [0, first) */
        SP_WR(leaf->num, first);
    } else {                                            /* leaf keeps [moved, num): to the front */
        uint32_t kept = leaf->num - moved;
        node_leaf_take(leaf, width, moved, kept, heads, vals, tags);
        node_leaf_set(leaf, width, heads, vals, tags, kept, kept);
    }
}

/*
 * Locked: the boundary between lower and upper (in key order) becomes sep (owned): lower's hi, upper's lo
 * and the parent's separator at sep_slot, three copies, replace the old ones (tree/keys.h). Returns upper's
 * old lo, retired but readable for the rest of this operation.
 */
static sp_key_t move_boundary(node_t *lower, node_t *upper, node_t *parent, uint32_t sep_slot, sp_key_t sep)
{
    sp_key_t old_hi = lower->hi, old_lo = upper->lo, old_sep = node_ikeys(parent)[sep_slot];
    sp_key_wr(lower->hi, sep);
    sp_key_wr(upper->lo, key_own(sep));
    sp_key_wr(node_ikeys(parent)[sep_slot], key_own(sep));
    SP_WR(node_iheads(parent)[sep_slot], sp_key_head(sep, parent->pfx));
    key_retire(old_hi);
    key_retire(old_lo);
    key_retire(old_sep);
    return old_lo;
}

int leaf_shift(sp_t *t, node_t **path, uint64_t *versions)
{
    node_t        *leaf = path[0], *parent = path[1];
    const uint32_t cap  = node_leaf_cap(t->kf);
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
        if (!lock_nodes(locks, seen, 3)) return -1;
        /* all three as read: nb is still leaf's neighbour under parent */
        SP_ASSERT(right ? leaf->next == nb : nb->next == leaf);
        node_leaf_settle(leaf, t->kf);                      /* its first or last entries move: in key order */
        uint32_t moved    = (cap - nb->num) / 2;
        uint32_t first    = right ? leaf->num - moved : 0;  /* leaf's entries [first, first + moved) go to nb */
        uint32_t sep_slot = right ? pos + 1 : pos;          /* the parent's separator that moves */
        node_t  *lower = right ? leaf : nb, *upper = right ? nb : leaf;   /* in key order */
        /* the new boundary: above lower's last key, no greater than upper's first */
        sp_key_t sep = key_own(leaf_separator(t, leaf, right ? first : moved));

        shift_entries(t, leaf, nb, right, first, moved, sep);
        sp_key_t old_lo = move_boundary(lower, upper, parent, sep_slot, sep);
        if (!right) {                       /* leaf starts higher: stored pointers to it may no longer be valid starts */
            hint_shift_t ev = {.leaf = leaf, .left = nb, .old_lo = old_lo, .new_lo = leaf->lo};
            hint_on_shift(&t->hint, &ev);
        }
        if (t->kf) {                        /* as after a split: new heads where the old ones tie and the fences share more */
            node_leaf_heads_update(leaf, t->kf);
            node_leaf_heads_update(nb, t->kf);
        }
        __atomic_fetch_add(&t->shifted, 1, __ATOMIC_RELAXED);
        unlock_nodes(locks, 3);
        return 1;
    }
    return 0;
}
