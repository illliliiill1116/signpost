/* arena.c -- the type-stable node arena: chunks carved into nodes, a cache per thread (mem.h, "Arena") */
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include "mem/internal.h"

#define CACHE_MAX   64                                      /* per-thread free nodes kept locally */
#define BATCH       32                                      /* nodes moved between cache and global pool */

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;   /* guards the four fields below */
static char   *chunk_cur;
static size_t  chunk_left;                                /* nodes left in the current chunk */
static node_t *gfree;                                     /* free nodes, chained through ->next */
static size_t  carved;
char         *mem_chunks[MEM_CHUNK_MAX];                  /* every chunk, in carving order; see mem.h */
size_t        mem_nchunks;                                /* published with a release store */
char         *mem_base;                                   /* set before the first chunk is published */

static size_t live;                                       /* atomic */

/* the address range of every chunk there can be, once; pages are only backed when touched. Readable whole,
   chunks not carved yet included (they read as zeros): node_from_index relies on it */
static void reserve(void)
{
    size_t bytes = MEM_CHUNK_MAX * MEM_CHUNK_BYTES;
    char  *p = mmap(NULL, bytes + MEM_CHUNK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) mem_die("cannot reserve the node arena (SP_ARENA_BITS)");
    char *a = (char *)(((uintptr_t)p + MEM_CHUNK_BYTES - 1) & ~(uintptr_t)(MEM_CHUNK_BYTES - 1));   /* aligned: see mem.h */
#if SP_FEAT_HUGEPAGE && defined(MADV_HUGEPAGE)
    madvise(a, bytes, MADV_HUGEPAGE);                          /* a hint only */
#endif
    mem_base = a;
}

/* caller holds mu; cut `want` nodes (at most) from the current chunk, starting a new one if needed */
static void carve(size_t want, tl_t *local)
{
    while (want--) {
        if (!chunk_left) {
            size_t id = mem_nchunks;
            if (id >= MEM_CHUNK_MAX) mem_die("node arena exhausted (SP_ARENA_BITS)");
            if (!mem_base) reserve();
            char *base = mem_base + id * MEM_CHUNK_BYTES;              /* fresh pages: already zero */
            ((mem_chunk_hdr_t *)base)->magic = MEM_CHUNK_MAGIC;
            ((mem_chunk_hdr_t *)base)->id    = (uint32_t)id;
            mem_chunks[id] = base;
            __atomic_store_n(&mem_nchunks, id + 1, __ATOMIC_RELEASE);
            chunk_cur  = base + SP_NODE_SIZE;                           /* slot 0 is the header */
            chunk_left = MEM_CHUNK_NODES - 1;
        }
        node_t *n = (node_t *)chunk_cur;
        chunk_cur += SP_NODE_SIZE;
        chunk_left--;
        carved++;
        SP_WR(n->level, SP_LEVEL_DEAD);
        SP_WR(n->next, local->cache);
        local->cache = n;
        local->ncache++;
    }
}

static void refill(tl_t *local)
{
    pthread_mutex_lock(&mu);
    while (local->ncache < BATCH && gfree) {
        node_t *n = gfree;
        gfree = n->next;
        SP_WR(n->next, local->cache);
        local->cache = n;
        local->ncache++;
    }
    if (!local->ncache) carve(BATCH, local);
    pthread_mutex_unlock(&mu);
}

/* push `count` nodes from the cache to the global pool */
static void spill(tl_t *local, unsigned count)
{
    pthread_mutex_lock(&mu);
    while (count-- && local->cache) {
        node_t *n = local->cache;
        local->cache = n->next;
        local->ncache--;
        SP_WR(n->next, gfree);
        gfree = n;
    }
    pthread_mutex_unlock(&mu);
}

node_t *node_alloc(void)
{
    tl_t *local = self();
    if (!local->cache) refill(local);
    node_t *n = local->cache;
    local->cache = n->next;
    local->ncache--;
    SP_ASSERT(!(n->ctrl & VL_WRITER) && n->level == SP_LEVEL_DEAD);
    SP_WR(n->next, NULL);
    SP_WR(n->num, 0);
    __atomic_fetch_add(&live, 1, __ATOMIC_RELAXED);
    return n;
}

/*
 * Back to the arena. Stale readers may still load from the node (they
 * validate and discard), so the fields they can see are written with SP_WR. In
 * a checked build the contents are scribbled over: a reader that wrongly
 * trusted a recycled node then sees nonsense instead of plausible old data.
 */
void arena_free(node_t *n)
{
    SP_ASSERT(!(n->ctrl & VL_WRITER));
    /* the fences' copies (tree/keys.h): past the grace period, nobody reads them; empty keys, never followed */
    const void *lo = sp_key_ptr(n->lo), *hi = sp_key_ptr(n->hi);
    sp_key_wr(n->lo, SP_KEY_MIN);
    sp_key_wr(n->hi, SP_KEY_MIN);
    free((void *)lo);
    free((void *)hi);
#if SP_CHECKS
    /* heads, values, keys: nonsense; a pointer faults. Not the last word, a leaf's update lock: it must stay 0 */
    for (size_t i = 0; i < (SP_NODE_SIZE - SP_HDR) / 8 - 1; i++) SP_WR(n->body[i], 0xDEADDEADDEADDEADull);
    SP_WR(n->num, 0xBAD);
#endif
    SP_WR(n->level, SP_LEVEL_DEAD);
    SP_WR(n->owner, 0);
    tl_t *local = self();
    SP_WR(n->next, local->cache);
    local->cache = n;
    local->ncache++;
    __atomic_fetch_sub(&live, 1, __ATOMIC_RELAXED);
    if (local->ncache > CACHE_MAX) spill(local, BATCH);
}

void node_release(node_t *n)
{
    arena_free(n);
}

node_t *mem_node_at(size_t i)
{
    pthread_mutex_lock(&mu);
    enum { PER = MEM_CHUNK_NODES - 1 };                        /* usable slots per chunk */
    node_t *n = i < carved ? (node_t *)(mem_chunks[i / PER] + (1 + i % PER) * SP_NODE_SIZE) : NULL;
    pthread_mutex_unlock(&mu);
    return n;
}

void mem_stats(mem_stats_t *st)
{
    pthread_mutex_lock(&mu);
    st->carved = carved;
    pthread_mutex_unlock(&mu);
    st->live = __atomic_load_n(&live, __ATOMIC_RELAXED);
}

void arena_thread_exit(tl_t *local)
{
    spill(local, local->ncache);
}
