/*
 * test.h -- a tiny test harness. Tests are plain programs: main() runs
 * checks, returns TEST_DONE(). CHECK never aborts, so one run shows every
 * failure; it is always active (independent of NDEBUG / SP_CHECKS).
 */
#ifndef SP_TEST_H
#define SP_TEST_H

#pragma GCC diagnostic ignored "-Wformat-zero-length"   /* CHECK(c) with no message */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "mem/mem.h"

/* tests name keys by integers (8-byte keys, key.h); these convert to and from the tree's key type */
#define KK(x) sp_key_from_u64(x)
#define KU(k) sp_key_u64(k)

/* failure count is shared between threads */
static long test_errs;

#define CHECK(c, ...)                                                           \
    do {                                                                        \
        if (!(c)) {                                                             \
            if (__atomic_fetch_add(&test_errs, 1, __ATOMIC_RELAXED) < 20) {     \
                fprintf(stderr, "FAIL %s:%d: %s -- ", __FILE__, __LINE__, #c);  \
                fprintf(stderr, "" __VA_ARGS__);                                \
                fprintf(stderr, "\n");                                          \
            }                                                                   \
        }                                                                       \
    } while (0)

/* retired garbage is freed first: sub-table pointers are stored as numbers, so a leak checker would report
   whatever is still in limbo as lost */
#define TEST_DONE()                                                             \
    (ebr_quiesce(), test_errs ? (fprintf(stderr, "%ld check(s) failed\n", test_errs), 1)       \
               : (puts("ok"), 0))

/* run fn(arg, thread_index) on n threads and join them */
typedef struct {
    void (*fn)(void *, int);
    void *arg;
    int   idx;
} test_thr_t;

static void *test_thr_main(void *p)
{
    test_thr_t *t = p;
    t->fn(t->arg, t->idx);
    return NULL;
}

static inline void test_parallel(int n, void (*fn)(void *, int), void *arg)
{
    pthread_t  th[64];
    test_thr_t ta[64];
    if (n > 64) n = 64;
    for (int i = 0; i < n; i++) {
        ta[i] = (test_thr_t){fn, arg, i};
        if (pthread_create(&th[i], NULL, test_thr_main, &ta[i])) { perror("pthread_create"); exit(2); }
    }
    for (int i = 0; i < n; i++) pthread_join(th[i], NULL);
}

#endif
