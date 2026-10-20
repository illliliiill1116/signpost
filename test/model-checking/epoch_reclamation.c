/*
 * epoch_reclamation.c -- epoch-based reclamation (src/mem/ebr.c, src/mem/mem.h) under GenMC (README.md):
 * nothing is freed while an operation that may still read it is running. This is the real ebr.c,
 * compiled into this file; the few things it takes from the rest of src/mem/ (the per-thread state, the
 * arena) are stand-ins below.
 *
 *   reader    ebr_enter, read the shared pointer, read the object behind it, ebr_exit: an operation.
 *   writer    replace the shared pointer, retire the old object (ebr_retire), then ebr_quiesce: advance
 *             the epoch as far as the running operations allow and free what that makes safe.
 *
 * GenMC reports any access to freed memory. The one ordering x86 relaxes (a store, then a load of another
 * word: ebr_enter's slot store and its re-read of the epoch) is exactly what ebr_enter's seq_cst is for.
 */
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* GenMC's C library has no calloc */
static void *model_calloc(size_t count, size_t size)
{
    void *p = malloc(count * size);
    if (p) memset(p, 0, count * size);
    return p;
}
#define calloc model_calloc

/* GenMC has no thread-local structs: mem.c's per-thread state becomes a thread-local pointer to it, set as a thread starts */
#define mem_tl (*model_tl)

#include "../../src/mem/ebr.c"

/* ---- stand-ins for the rest of src/mem/ (mem.c, arena.c) ---- */
__thread tl_t *model_tl;
static tl_t    model_tl_of[3];                           /* main, reader, writer */
void mem_tl_init(void) { mem_tl.inited = 1; }           /* no thread-exit hook: the threads leave nothing behind */
void mem_die(const char *message) { (void)message; abort(); }
void arena_free(node_t *n) { free(n); }

/* ---- the model ---- */
typedef struct { uint64_t value; } object_t;
static object_t *shared;                                 /* atomic */

static void free_object(void *p) { free(p); }

static void *reader(void *argument)
{
    (void)argument;
    model_tl = &model_tl_of[1];
    ebr_enter();
    object_t *o = __atomic_load_n(&shared, __ATOMIC_ACQUIRE);
    assert(o->value == 1 || o->value == 2);              /* read while it may be retired: must not be freed */
    ebr_exit();
    return NULL;
}

static void *writer(void *argument)
{
    (void)argument;
    model_tl = &model_tl_of[2];
    object_t *fresh = malloc(sizeof *fresh);
    fresh->value = 2;
    object_t *old = __atomic_exchange_n(&shared, fresh, __ATOMIC_ACQ_REL);
    ebr_retire(old, free_object);
    ebr_quiesce();
    return NULL;
}

int main(void)
{
    model_tl = &model_tl_of[0];
    shared = malloc(sizeof *shared);
    shared->value = 1;
    pthread_t threads[2];
    pthread_create(&threads[0], NULL, reader, NULL);
    pthread_create(&threads[1], NULL, writer, NULL);
    for (int i = 0; i < 2; i++) pthread_join(threads[i], NULL);
    return 0;
}
