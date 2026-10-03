/* tab.c -- freeing, retiring and sizing the hierarchy */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

void hint_zloc_free_tree(void *p)
{
    zloc_tab_t *tab = p;
    if (!tab) return;
    for (uint64_t b = 0; b < tab->nb; b++)
        if (hent_is_sub(tab->e[b])) hint_zloc_free_tree(hent_sub_ptr(tab->e[b]));
    free(tab);
}

static void free_alone(void *p) { free(p); }

void zloc_retire_alone(zloc_tab_t *tab)
{
    ebr_retire(tab, free_alone);
}

void zloc_retire_tree(zloc_tab_t *tab)
{
    ebr_retire(tab, hint_zloc_free_tree);
}

/* bytes of a table and everything below it */
static uint64_t tree_bytes(const zloc_tab_t *tab)
{
    uint64_t n = tab_bytes(tab->nb, tab->depth);
    for (uint64_t b = 0; b < tab->nb; b++) {
        uint64_t e = SP_RD_ACQ(tab->e[b]);                  /* repairs CAS entries meanwhile */
        if (hent_is_sub(e)) n += tree_bytes(hent_sub_ptr(e));
    }
    return n;
}

void hint_zloc_stats(hint_zloc_t *h, hint_stats_t *st)
{
    ebr_enter();                                            /* the tables it walks may be retired meanwhile */
    zloc_tab_t *top = __atomic_load_n(&h->cur, __ATOMIC_ACQUIRE);
    st->bytes = top ? tree_bytes(top) : 0;
    ebr_exit();
    st->rebuilds = h->rebuilds;
    st->repairs  = h->repairs + h->refits + h->relays + h->deepened;
}

int zloc_push(void ***v, size_t *n, size_t *cap, void *p)
{
    if (*n == *cap) {
        size_t c = *cap ? 2 * *cap : 16;
        void **nv = realloc(*v, c * sizeof *nv);
        if (!nv) return -1;
        *v = nv;
        *cap = c;
    }
    (*v)[(*n)++] = p;
    return 0;
}
