/*
 * events.c -- splits and unlinks, as zoom: called with the tree's locks held, so they rewrite at most
 * SP_ZLOC_SET_CAP leaf-pair entries; what they do not reach still names a valid start, and repair or a
 * fit takes it up. on_split also asks for the seed, and for a whole-tree fit once the tree has doubled.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/*
 * The buckets that start in [from, to) now belong to `owner`; `succ` is the leaf that starts at
 * `to`. Leaf-pair entries are rewritten, sub-tables are entered (the pointer stays), and each
 * visited entry costs one unit of the shared budget: the locks are held, so the work is bounded.
 * An entry we do not reach still names a leaf with lo <= its bucket start, which is all a hint needs.
 */
static void fill(zloc_tab_t *tab, uint32_t oi, uint64_t from, uint64_t to, uint32_t si, uint64_t nf, unsigned *budget)
{
    if (to <= tab->base) return;
    uint64_t b = from > tab->base ? (from - tab->base) >> tab->shift : 0;    /* the bucket that contains `from` */
    for (; b < tab->nb && *budget; b++) {
        uint64_t s = tab->base + (b << tab->shift);
        if (s >= to) break;
        (*budget)--;
        uint64_t e = SP_RD_ACQ(tab->e[b]);
        if (hent_is_sub(e)) {                               /* a sub-table that overlaps the range, even if its bucket starts before it */
            zloc_tab_t *sub = hent_sub_ptr(e);
            if (s >= from && sub->base >= from) SP_WR(sub->pre, hent_make(sub->base, sub->shift, oi, 0, 0));
            fill(sub, oi, from, to, si, nf, budget);
        } else if (s >= from) {                             /* the bucket that contains `from` but starts before it is fixed by the caller */
            HINT_TOUCH(&tab->e[b]);
            SP_WR(tab->e[b], hent_make(s, tab->shift, oi, si, nf));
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
    zloc_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (tab) {
        uint64_t rl = zloc_proj(tab, ev->right_lo), rh = zloc_proj(tab, ev->right_hi), s, b;
        zloc_tab_t *at;
        unsigned budget = SP_ZLOC_SET_CAP;
        fill(tab, idx_of(right), rl, rh, idx_of(ev->succ), ev->succ ? rh : 0, &budget);

        /* the bucket that contains right_lo but starts before it: its `next` is now `right` */
        if (locate(tab, rl, &at, &b, &s)) {
            if (s < rl) {
                HINT_TOUCH(&at->e[b]);
                uint64_t old = SP_RD(at->e[b]), ll = zloc_proj(tab, ev->left_lo);
                uint32_t li = idx_of(left);
                uint32_t leaf = ll <= s ? li : hent_e_leaf(old);
                if (ll > s && hent_e_next(old) == li)
                    ;                                       /* `left` starts inside this bucket and already serves keys >= its start */
                else
                    swap_entry(at, b, old, hent_make(s, at->shift, leaf, idx_of(right), rl));
            }
        }
    }

    /* the seed when there is nothing yet; once the tree has doubled since the top table was fitted, a fit relay */
    if (!SP_RD(h->refit) && (tab ? leaves > 2 * __atomic_load_n(&h->built_leaves, __ATOMIC_RELAXED) + 16 : leaves >= SP_ZLOC_MIN_LEAVES)) {
        SP_WR(h->refit, 1);
        SP_WR(h->duty, 1);
    }
}

void hint_zloc_on_unlink(hint_zloc_t *h, const hint_unlink_t *ev)
{
    __atomic_sub_fetch(&h->leaves, 1, __ATOMIC_RELAXED);
    zloc_tab_t *tab = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    if (!tab) return;
    uint64_t dl = zloc_proj(tab, ev->dead_lo), dh = zloc_proj(tab, ev->dead_hi), b, s;
    zloc_tab_t *at;
    node_t *succ = ev->succ;
    uint64_t nf = succ ? dh : 0;
    unsigned budget = SP_ZLOC_SET_CAP;
    fill(tab, idx_of(ev->left), dl, dh, idx_of(succ), nf, &budget);

    /* the bucket that starts before dead_lo and named `dead` as its `next` */
    if (locate(tab, dl, &at, &b, &s) && s < dl) {
        HINT_TOUCH(&at->e[b]);
        uint64_t old = SP_RD(at->e[b]);
        if (hent_e_next(old) == idx_of(ev->dead))
            swap_entry(at, b, old, hent_make(s, at->shift, hent_e_leaf(old), idx_of(succ), nf));
    }
}
