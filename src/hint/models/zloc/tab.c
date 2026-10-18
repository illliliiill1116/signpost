/* tab.c -- freeing, retiring and sizing the hierarchy */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

void hint_zloc_free_tree(void *table)
{
    zloc_tab_t *tab = table;
    if (!tab) return;
    for (uint64_t bucket = 0; bucket < tab->nbuckets; bucket++)
        if (hent_is_sub(tab->entry[bucket])) hint_zloc_free_tree(hent_sub_ptr(tab->entry[bucket]));
    free(tab);
}

static void free_alone(void *table) { free(table); }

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
    uint64_t bytes = tab_bytes(tab->nbuckets, !tab->depth || tab->lens_off);
    for (uint64_t bucket = 0; bucket < tab->nbuckets; bucket++) {
        uint64_t entry = SP_RD_ACQ(tab->entry[bucket]);     /* repairs CAS entries meanwhile */
        if (hent_is_sub(entry)) bytes += tree_bytes(hent_sub_ptr(entry));
    }
    return bytes;
}

void hint_zloc_stats(hint_zloc_t *z, hint_stats_t *st)
{
    ebr_enter();                                            /* the tables it walks may be retired meanwhile */
    zloc_tab_t *top = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    st->bytes = top ? tree_bytes(top) : 0;
    ebr_exit();
    st->rebuilds = z->rebuilds;
    st->repairs  = z->repairs + z->refits + z->relays + z->deepened;
}

/* append item to the growing array *items (count used of cap); -1 if out of memory */
int zloc_push(void ***items, size_t *count, size_t *cap, void *item)
{
    if (*count == *cap) {
        size_t grown = *cap ? 2 * *cap : 16;
        void **moved = realloc(*items, grown * sizeof *moved);
        if (!moved) return -1;
        *items = moved;
        *cap = grown;
    }
    (*items)[(*count)++] = item;
    return 0;
}
