/*
 * events.c -- splits and unlinks, as zoom: called with the tree's locks held, so they rewrite at most
 * SP_ZLOC_SET_CAP leaf-pair entries; what they do not reach still names a valid start, and repair or a
 * fit takes it up. on_split also asks for the seed, and for a whole-tree fit once the tree has doubled.
 *
 * A split of leaf L at key R:
 *
 *     before    |---------------------- L ----------------------|  S ...
 *     after     |------- L -------|------------ R --------------|  S ...
 *                                 right_lo                      right_hi
 *     buckets       | x |  y  | . | . | . | . |
 *                         ^ starts before right_lo: its `next` becomes R (the caller's fix-up)
 *                               ^ ^ ^ ^ start inside [right_lo, right_hi): they now belong to R (fill)
 *
 * An unlink is the same with the dead leaf's range going to its left neighbour.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/* replace a leaf-pair entry with `replacement` unless it changed since `old` was read (then the newer one stays):
   never one that became a sub-table meanwhile (a deepen published it; overwritten, it would be lost) */
static inline void swap_entry(zloc_tab_t *tab, uint64_t bucket, uint64_t old, uint64_t replacement)
{
    if (replacement != old && !hent_is_sub(old))
        __atomic_compare_exchange_n(&tab->entry[bucket], &old, replacement, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

/*
 * The buckets that start in [lo, hi) (leaf starts: zloc_start_lens, under the lens of each table) now
 * belong to leaf `owner`; leaf `succ` (0: none) starts at hi. Leaf-pair entries are rewritten, sub-tables
 * are entered (the pointer stays; one with a deeper lens projects lo and hi again), and each visited entry
 * costs one unit of the shared budget: the locks are held, so the work is bounded. An entry we do not
 * reach still names a leaf with lo <= its bucket start, which is all a hint needs.
 */
static void fill(zloc_tab_t *tab, const zloc_lens_t *lens, uint32_t owner, sp_key_t lo, sp_key_t hi, uint32_t succ, unsigned *budget)
{
    uint64_t from = zloc_start_lens(lens, lo), to = zloc_start_lens(lens, hi), succ_lo = succ ? to : 0;
    if (to <= tab->base) return;
    uint64_t bucket = from > tab->base ? (from - tab->base) >> tab->shift : 0;   /* the bucket that contains `from` */
    for (; bucket < tab->nbuckets && *budget; bucket++) {
        uint64_t start = zloc_bucket_start(tab, bucket);
        if (start >= to) break;
        (*budget)--;
        uint64_t entry = SP_RD_ACQ(tab->entry[bucket]);
        if (hent_is_sub(entry)) {                           /* a sub-table that overlaps the range, even if its bucket starts before it */
            zloc_tab_t        *sub      = hent_sub_ptr(entry);
            const zloc_lens_t *sub_lens = zloc_tab_lens(sub, lens);
            if (start >= from && sub->base >= zloc_start_lens(sub_lens, lo))
                SP_WR(sub->below, hent_make(sub->base, sub->shift, owner, 0, 0));
            fill(sub, sub_lens, owner, lo, hi, succ, budget);
        } else if (start >= from) {                         /* the bucket that contains `from` but starts before it is fixed by the caller */
            HINT_TOUCH(&tab->entry[bucket]);              /* a CAS: a deepen may have made it a sub-table meanwhile (that stays) */
            swap_entry(tab, bucket, entry, hent_make(start, tab->shift, owner, succ, succ_lo));
        }
    }
}

void hint_zloc_on_split(hint_zloc_t *z, const hint_split_t *ev)
{
    uint64_t    leaves = __atomic_add_fetch(&z->leaves, 1, __ATOMIC_RELAXED);
    zloc_tab_t *top    = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    if (top && ZLOC_ON(EVENTS)) {
        unsigned budget = SP_ZLOC_SET_CAP;
        fill(top, zloc_lens(top), node_number(ev->right), ev->right_lo, ev->right_hi, node_number(ev->succ), &budget);

        /* the bucket that contains right_lo but starts before it: its `next` is now `right` */
        zloc_where_t at;
        if (locate(top, ev->right_lo, 1, &at) && at.start < at.proj) {
            zloc_tab_t *tab = at.tab;
            uint64_t right_lo = at.proj;
            HINT_TOUCH(&tab->entry[at.bucket]);
            uint64_t old     = SP_RD(tab->entry[at.bucket]), left_lo = zloc_start_lens(at.lens, ev->left_lo);
            uint32_t left    = node_number(ev->left);
            uint32_t holder  = left_lo <= at.start ? left : hent_leaf(old);    /* who holds the bucket's start */
            int left_is_next = left_lo > at.start && hent_next(old) == left;
            if (!left_is_next)                              /* (else `left` starts inside and already serves keys >= its start) */
                swap_entry(tab, at.bucket, old, hent_make(at.start, tab->shift, holder, node_number(ev->right), right_lo));
        }
    }

    /* the seed when there is nothing yet; once the tree has doubled since the top table was fitted, a fit relay */
    int due = top ? ZLOC_ON(REGROW) && leaves > 2 * __atomic_load_n(&z->built_leaves, __ATOMIC_RELAXED) + 16
                  : leaves >= SP_ZLOC_MIN_LEAVES;
    if (!SP_RD(z->want_whole) && due) {
        SP_WR(z->want_whole, 1);
        SP_WR(z->duty, 1);
    }
}

/*
 * Keys [lo, hi), which leaf `from` held, are left's now; `succ` (NULL at the end) starts at hi. An unlink
 * gives all of from's range (succ: the leaf after it), a shift the start of it (succ: from itself).
 */
static void give_left(zloc_tab_t *top, node_t *from, node_t *left, sp_key_t lo_key, sp_key_t hi_key, node_t *succ)
{
    unsigned budget = SP_ZLOC_SET_CAP;
    fill(top, zloc_lens(top), node_number(left), lo_key, hi_key, node_number(succ), &budget);

    /* the bucket that starts before lo and named `from` as its `next` */
    zloc_where_t at;
    if (locate(top, lo_key, 1, &at) && at.start < at.proj) {
        zloc_tab_t *tab = at.tab;
        uint64_t succ_lo = succ ? zloc_start_lens(at.lens, hi_key) : 0;
        HINT_TOUCH(&tab->entry[at.bucket]);
        uint64_t old = SP_RD(tab->entry[at.bucket]);
        if (hent_next(old) == node_number(from))
            swap_entry(tab, at.bucket, old, hent_make(at.start, tab->shift, hent_leaf(old), node_number(succ), succ_lo));
    }
}

void hint_zloc_on_unlink(hint_zloc_t *z, const hint_unlink_t *ev)
{
    __atomic_sub_fetch(&z->leaves, 1, __ATOMIC_RELAXED);
    zloc_tab_t *top = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    if (!top || !ZLOC_ON(EVENTS)) return;
    give_left(top, ev->dead, ev->left, ev->dead_lo, ev->dead_hi, ev->succ);
}

void hint_zloc_on_shift(hint_zloc_t *z, const hint_shift_t *ev)
{
    zloc_tab_t *top = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    if (!top || !ZLOC_ON(EVENTS)) return;
    give_left(top, ev->leaf, ev->left, ev->old_lo, ev->new_lo, ev->leaf);
}
