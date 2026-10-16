/*
 * events.c -- splits and unlinks, as zoom: called with the tree's locks held, so they rewrite at most
 * SP_ZLOC_SET_CAP leaf-pair entries; what they do not reach still names a valid start, and repair or a
 * fit takes it up. on_split also asks for the seed, and for a whole-tree fit once the tree has doubled.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/*
 * The buckets that start in [from, to) now belong to leaf `owner`; leaf `succ` starts at projected key
 * succ_lo (0: no succ). Leaf-pair entries are rewritten, sub-tables are entered (the pointer stays), and
 * each visited entry costs one unit of the shared budget: the locks are held, so the work is bounded.
 * An entry we do not reach still names a leaf with lo <= its bucket start, which is all a hint needs.
 */
static void fill(zloc_tab_t *tab, uint32_t owner, uint64_t from, uint64_t to, uint32_t succ, uint64_t succ_lo, unsigned *budget)
{
    if (to <= tab->base) return;
    uint64_t b = from > tab->base ? (from - tab->base) >> tab->shift : 0;    /* the bucket that contains `from` */
    for (; b < tab->nb && *budget; b++) {
        uint64_t s = zloc_bucket_start(tab, b);
        if (s >= to) break;
        (*budget)--;
        uint64_t e = SP_RD_ACQ(tab->e[b]);
        if (hent_is_sub(e)) {                               /* a sub-table that overlaps the range, even if its bucket starts before it */
            zloc_tab_t *sub = hent_sub_ptr(e);
            if (s >= from && sub->base >= from) SP_WR(sub->pre, hent_make(sub->base, sub->shift, owner, 0, 0));
            fill(sub, owner, from, to, succ, succ_lo, budget);
        } else if (s >= from) {                             /* the bucket that contains `from` but starts before it is fixed by the caller */
            HINT_TOUCH(&tab->e[b]);
            SP_WR(tab->e[b], hent_make(s, tab->shift, owner, succ, succ_lo));
        }
    }
}

static inline void swap_entry(zloc_tab_t *tab, uint64_t b, uint64_t old, uint64_t nw)
{
    if (nw != old) __atomic_compare_exchange_n(&tab->e[b], &old, nw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

void hint_zloc_on_split(hint_zloc_t *h, const hint_split_t *ev)
{
    node_t *left = ev->left, *right = ev->right;
    uint64_t leaves = __atomic_add_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (top && ZLOC_ON(EVENTS)) {
        uint64_t rl = zloc_proj(top, ev->right_lo), rh = zloc_proj(top, ev->right_hi);
        unsigned budget = SP_ZLOC_SET_CAP;
        fill(top, idx_of(right), rl, rh, idx_of(ev->succ), ev->succ ? rh : 0, &budget);

        /* the bucket that contains right_lo but starts before it: its `next` is now `right` */
        where_t w;
        if (locate(top, rl, &w) && w.s < rl) {
            zloc_tab_t *at = w.tab;
            HINT_TOUCH(&at->e[w.b]);
            uint64_t old = SP_RD(at->e[w.b]), ll = zloc_proj(top, ev->left_lo);
            uint32_t li = idx_of(left);
            uint32_t leaf = ll <= w.s ? li : hent_e_leaf(old);
            if (ll > w.s && hent_e_next(old) == li)
                ;                                           /* `left` starts inside this bucket and already serves keys >= its start */
            else
                swap_entry(at, w.b, old, hent_make(w.s, at->shift, leaf, idx_of(right), rl));
        }
    }

    /* the seed when there is nothing yet; once the tree has doubled since the top table was fitted, a fit relay */
    if (!SP_RD(h->want_whole) && (top ? ZLOC_ON(REGROW) && leaves > 2 * __atomic_load_n(&h->built_leaves, __ATOMIC_RELAXED) + 16 : leaves >= SP_ZLOC_MIN_LEAVES)) {
        SP_WR(h->want_whole, 1);
        SP_WR(h->duty, 1);
    }
}

void hint_zloc_on_unlink(hint_zloc_t *h, const hint_unlink_t *ev)
{
    __atomic_sub_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!top || !ZLOC_ON(EVENTS)) return;
    uint64_t dl = zloc_proj(top, ev->dead_lo), dh = zloc_proj(top, ev->dead_hi);
    node_t *succ = ev->succ;
    uint64_t succ_lo = succ ? dh : 0;
    unsigned budget = SP_ZLOC_SET_CAP;
    fill(top, idx_of(ev->left), dl, dh, idx_of(succ), succ_lo, &budget);

    /* the bucket that starts before dead_lo and named `dead` as its `next` */
    where_t w;
    if (locate(top, dl, &w) && w.s < dl) {
        zloc_tab_t *at = w.tab;
        HINT_TOUCH(&at->e[w.b]);
        uint64_t old = SP_RD(at->e[w.b]);
        if (hent_e_next(old) == idx_of(ev->dead))
            swap_entry(at, w.b, old, hent_make(w.s, at->shift, hent_e_leaf(old), idx_of(succ), succ_lo));
    }
}
