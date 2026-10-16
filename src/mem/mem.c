/* mem.c -- per-thread state shared by the arena (arena.c) and EBR (ebr.c), and its exit hook; the contract is in mem.h */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "mem/internal.h"

__thread tl_t mem_tl;
static pthread_key_t  tl_key;
static pthread_once_t tl_once = PTHREAD_ONCE_INIT;

void mem_die(const char *msg)
{
    fprintf(stderr, "signpost: %s\n", msg);
    abort();
}

static void tl_exit(void *p)
{
    tl_t *local = p;
    ebr_thread_exit(local);
    arena_thread_exit(local);
    local->inited = 0;
}

static void tl_make_key(void) { pthread_key_create(&tl_key, tl_exit); }

void mem_tl_init(void)
{
    pthread_once(&tl_once, tl_make_key);
    pthread_setspecific(tl_key, &mem_tl);               /* non-NULL value: tl_exit runs at thread exit */
    mem_tl.inited = 1;
}
