/*
 * version_lock.c -- the version lock (src/base/lock.h) as a seqlock, under GenMC (README.md): a reader whose
 * vl_valid succeeds saw no write half done. lock.h's own comment says why its fences are what they are and
 * that ThreadSanitizer cannot check them (the tsan build drops them); this checks them, on every execution
 * the memory model allows.
 *
 *   writers   two threads, each: read the version, take the lock with it (vl_upgrade; on failure, give up),
 *             write both data words with the new value, vl_unlock. One of them instead makes a quiet
 *             update (vl_abort: one word changed, the version given back as it was), which lock.h allows.
 *   reader    read the version, both words, validate: if valid, the words must be equal (no torn write
 *             seen), and the quiet update's word may be old or new.
 */
#include <assert.h>
#include <pthread.h>
#include "base/lock.h"

static vlock_t  ctrl;
static uint64_t first, second;          /* written together, under the lock */
static uint64_t quiet;                   /* the one word of a quiet update */

static void *writer(void *argument)
{
    uint64_t value = (uint64_t)(uintptr_t)argument;
    uint64_t v     = vl_load(&ctrl);
    if (!vl_upgrade(&ctrl, v)) return NULL;
    SP_WR(first, value);
    SP_WR(second, value);
    vl_unlock(&ctrl);
    return NULL;
}

static void *quiet_writer(void *argument)
{
    (void)argument;
    uint64_t v = vl_load(&ctrl);
    if (!vl_upgrade(&ctrl, v)) return NULL;
    SP_WR(quiet, 7);
    vl_abort(&ctrl, v);
    return NULL;
}

static void *reader(void *argument)
{
    (void)argument;
    uint64_t v = vl_load(&ctrl);
    if (v & VL_WRITER) return NULL;
    uint64_t a = SP_RD(first), b = SP_RD(second), q = SP_RD(quiet);
    if (vl_valid(&ctrl, v)) {
        assert(a == b);                  /* both words of one write, or of none */
        assert(q == 0 || q == 7);
    }
    return NULL;
}

int main(void)
{
    pthread_t threads[4];
    pthread_create(&threads[0], NULL, writer, (void *)1);
    pthread_create(&threads[1], NULL, writer, (void *)2);
    pthread_create(&threads[2], NULL, quiet_writer, NULL);
    pthread_create(&threads[3], NULL, reader, NULL);
    for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);
    return 0;
}
