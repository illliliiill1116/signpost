/*
 * keys.h -- keys the tree stores: node fences (lo, hi) and internal separators.
 *
 * A key longer than 8 bytes points at its bytes (key.h). A key the tree is handed borrows them (the
 * caller's buffer, a record); a key the tree stores owns a copy, made by key_own, with exactly one owner:
 * a fence or a separator slot. Moving a key between owners moves the pointer and clears the source.
 * A copy replaced while readers may still hold it goes through EBR (key_retire); a node's fences are
 * freed with the node (mem/arena.c, arena_free), after its grace period.
 */
#ifndef SP_TREE_KEYS_H
#define SP_TREE_KEYS_H

#include <stdlib.h>
#include <string.h>
#include "base/key.h"
#include "mem/mem.h"

/* a copy the caller owns (keys of up to 8 bytes need none: their bytes are the head) */
static inline sp_key_t key_own(sp_key_t k)
{
    sp_key_t o = {k.h, k.pl & ~SP_KEY_PTR_};
    size_t   len = sp_key_len(k);
    if (len <= 8 || sp_key_pinf(k)) return o;
    uint8_t *p = malloc(len);
    if (!p || !sp_key_ptr_ok(p)) abort();
    memcpy(p, sp_key_ptr(k), len);
    o.pl |= (uint64_t)(uintptr_t)p;
    return o;
}

static inline void key_free_bytes_(void *p) { free(p); }

/* an owned key that readers may still see: freed after the grace period */
static inline void key_retire(sp_key_t k)
{
    if (sp_key_ptr(k)) ebr_retire((void *)sp_key_ptr(k), key_free_bytes_);
}

/* an owned key nobody else can see (a quiescent tree, a node past its grace period) */
static inline void key_free(sp_key_t k)
{
    if (sp_key_ptr(k)) free((void *)sp_key_ptr(k));
}

#endif
