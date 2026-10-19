/* tab.c -- freeing, retiring and sizing the hierarchy (its tables and segments) */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

void hint_zloc_free_tree(void *table)
{
    zloc_tab_t *tab = table;
    if (!tab) return;
    for (uint64_t bucket = 0; bucket < tab->nbuckets; bucket++) {
        uint64_t entry = tab->entry[bucket];
        if (hent_is_seg(entry))      zloc_seg_free(hent_sub_ptr(entry));
        else if (hent_is_sub(entry)) hint_zloc_free_tree(hent_sub_ptr(entry));
    }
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

void zloc_retire_entry(uint64_t entry)
{
    if (hent_is_seg(entry))      ebr_retire(hent_sub_ptr(entry), zloc_seg_free);
    else if (hent_is_sub(entry)) zloc_retire_tree(hent_sub_ptr(entry));
}

/* bytes of a table and everything below it */
static uint64_t tree_bytes(const zloc_tab_t *tab)
{
    uint64_t bytes = tab_bytes(tab->nbuckets, tab->depth);
    for (uint64_t bucket = 0; bucket < tab->nbuckets; bucket++) {
        uint64_t entry = SP_RD_ACQ(tab->entry[bucket]);     /* repairs CAS entries meanwhile */
        if (hent_is_seg(entry))      bytes += ((const zloc_seg_t *)hent_sub_ptr(entry))->bytes;
        else if (hent_is_sub(entry)) bytes += tree_bytes(hent_sub_ptr(entry));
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
    st->repairs  = z->repairs + z->refits + z->relays + z->deepened + z->segments;
}

/* *items with room for one more of `size` bytes past `count` (*cap grows when it must), NULL if out of memory */
static void *grow(void *items, size_t count, size_t *cap, size_t size)
{
    if (count < *cap) return items;
    size_t grown = *cap ? 2 * *cap : 16;
    void  *moved = realloc(items, grown * size);
    if (moved) *cap = grown;
    return moved;
}

/* append item to the growing array *items (count used of cap); -1 if out of memory */
int zloc_push(void ***items, size_t *count, size_t *cap, void *item)
{
    void **room = grow(*items, *count, cap, sizeof *room);
    if (!room) return -1;
    *items = room;
    room[(*count)++] = item;
    return 0;
}

/* the same for an array of words */
int zloc_push_word(uint64_t **items, size_t *count, size_t *cap, uint64_t item)
{
    uint64_t *room = grow(*items, *count, cap, sizeof *room);
    if (!room) return -1;
    *items = room;
    room[(*count)++] = item;
    return 0;
}
