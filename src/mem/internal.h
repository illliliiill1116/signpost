/* internal.h -- what the arena (arena.c) and EBR (ebr.c) share: the per-thread state and its exit hook (mem.c) */
#ifndef SP_MEM_INTERNAL_H
#define SP_MEM_INTERNAL_H

#include "mem/mem.h"

typedef struct {
    node_t  *head;
    uint64_t ep;       /* epoch of the nodes in this bucket */
} limbo_t;

/* anything that is not a node: a hint table, say. Records are malloc'ed, retiring is rare. */
typedef struct garb {
    struct garb *next;
    void        *p;
    void       (*fn)(void *);
} garb_t;

typedef struct {
    garb_t  *head;
    uint64_t ep;
} gbucket_t;

typedef struct {
    int      inited;
    node_t  *cache;      /* the arena's free nodes kept by this thread */
    unsigned ncache;
    limbo_t   limbo[3];  /* EBR: retired, by epoch mod 3 */
    gbucket_t garbage[3];
    unsigned  since_scan;
} tl_t;

extern __thread tl_t mem_tl;
void mem_tl_init(void);                                 /* arms the thread-exit hook */

static inline tl_t *self(void)
{
    if (__builtin_expect(!mem_tl.inited, 0)) mem_tl_init();
    return &mem_tl;
}

void mem_die(const char *msg);

/* arena.c */
void arena_free(node_t *n);                             /* back to this thread's cache */
void arena_thread_exit(tl_t *l);                        /* the cache back to the global pool */

/* ebr.c */
void ebr_thread_exit(tl_t *l);                          /* hand the buckets to whoever reclaims next, release the slot */

#endif
