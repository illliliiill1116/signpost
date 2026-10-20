/*
 * key_publication.c -- a key copy published into a node that readers are reading (src/base/key.h,
 * sp_key_wr / sp_key_rd; src/tree/keys.h, key_own), under GenMC (README.md).
 *
 * A descent compares a separator's bytes when its head ties the key's (node_route_tie_, src/node/search.h),
 * and validates the node only before the first such compare: a later tie in the same search reads a
 * separator, then its bytes, with nothing in between. So the bytes behind a pointer must be visible to
 * whoever sees the pointer, which only the pointer word's release store and acquire load give
 * (the race ThreadSanitizer found, fixed in 37db9ee).
 *
 *   writer   lock the node with the version it read, replace the separator with a new copy (key_own:
 *            malloc and memcpy), unlock. The old copy is left alone (in the tree it goes to EBR).
 *   reader   read the version, validate once (as for an earlier tie), then read the separator and
 *            compare it with a key whose head ties it: its bytes are read.
 */
#include <assert.h>
#include <pthread.h>
#include <string.h>

/* GenMC takes no memcpy or memcmp of a length it does not know at compile time: byte loops instead (the
   bytes are what is checked here, not how they are copied) */
static void *model_memcpy(void *to, const void *from, size_t n)
{
    for (size_t i = 0; i < n; i++) ((volatile uint8_t *)to)[i] = ((const uint8_t *)from)[i];
    return to;
}
static int model_memcmp(const void *a, const void *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t x = ((const volatile uint8_t *)a)[i], y = ((const volatile uint8_t *)b)[i];
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}
#define memcpy model_memcpy
#define memcmp model_memcmp

#include "tree/keys.h"

static vlock_t  ctrl;
static sp_key_t separator;

#define KEY_LEN 41
static uint8_t *old_bytes, *new_bytes, *probe;           /* on the heap: GenMC's static and stack addresses do not fit a key's 55-bit pointer */

static uint8_t *heap_copy(const char *text)
{
    uint8_t *p = malloc(KEY_LEN);
    model_memcpy(p, text, KEY_LEN);
    return p;
}

static void *writer(void *argument)
{
    (void)argument;
    uint64_t v = vl_load(&ctrl);
    if (!vl_upgrade(&ctrl, v)) return NULL;
    sp_key_wr(separator, key_own(sp_key_from_bytes(new_bytes, KEY_LEN)));
    vl_unlock(&ctrl);
    return NULL;
}

static void *reader(void *argument)
{
    (void)argument;
    uint64_t v = vl_load(&ctrl);
    if (v & VL_WRITER || !vl_valid(&ctrl, v)) return NULL;   /* the validation an earlier tie made */
    sp_key_t key = sp_key_from_bytes(probe, KEY_LEN);
    sp_key_t sep = sp_key_rd(separator);
    int      le  = sp_key_le(sep, key);                       /* equal heads, both long: reads sep's bytes */
    if (vl_valid(&ctrl, v)) assert(le == (v == 0));           /* before the write: the old separator, below the probe; after it, the new one, above */
    return NULL;
}

int main(void)
{
    old_bytes = heap_copy("https://example.com/tenant/01/item/000100");
    new_bytes = heap_copy("https://example.com/tenant/01/item/000200");
    probe     = heap_copy("https://example.com/tenant/01/item/000150");
    separator = key_own(sp_key_from_bytes(old_bytes, KEY_LEN));
    pthread_t threads[2];
    pthread_create(&threads[0], NULL, writer, NULL);
    pthread_create(&threads[1], NULL, reader, NULL);
    for (int i = 0; i < 2; i++) pthread_join(threads[i], NULL);
    return 0;
}
