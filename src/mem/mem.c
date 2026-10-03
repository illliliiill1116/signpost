/* mem.c -- arena and EBR; the contract is in mem.h */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem/mem.h"
#include <sys/mman.h>

#define CACHE_MAX   64                                      /* per-thread free nodes kept locally */
#define BATCH       32                                      /* nodes moved between cache and global pool */

static void die(const char *msg)
{
    fprintf(stderr, "signpost: %s\n", msg);
    abort();
}

/* ---- global state ---- */

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;   /* guards the four fields below and `orphans` */
static char   *chunk_cur;
static size_t  chunk_left;                                /* nodes left in the current chunk */
static node_t *gfree;                                     /* free nodes, chained through ->next */
static size_t  carved;
char         *mem_chunks[MEM_CHUNK_MAX];                  /* every chunk, in carving order; see mem.h */
size_t        mem_nchunks;                                /* published with a release store */
char         *mem_base;                                   /* set before the first chunk is published */

static size_t live;                                       /* atomic */

#if SP_FEAT_EBR
uint64_t           ebr_epoch = 2;
__thread ebr_slot_t *ebr_my_slot;
static ebr_slot_t  slots[SP_MAX_THREADS] __attribute__((aligned(SP_CACHE_LINE)));
static unsigned    slots_hi;                               /* atomic: 1 + highest slot index ever claimed */
#endif

#if SP_FEAT_EBR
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

/* what a thread leaves behind when it exits: one bucket of one kind */
typedef struct orphan {
    struct orphan *next;
    node_t        *nodes;      /* either this ... */
    garb_t        *garbage;    /* ... or this */
    uint64_t       ep;
} orphan_t;
static orphan_t *orphans;                                 /* under mu */
static size_t    orphan_count;                            /* atomic hint: skip mu when 0 */
#endif

#if SP_RECLAIM == SP_RECLAIM_PARK
static node_t *parked;                                    /* under mu */
#endif

typedef struct {
    int      inited;
    node_t  *cache;
    unsigned ncache;
#if SP_FEAT_EBR
    limbo_t   limbo[3];
    gbucket_t garbage[3];
    unsigned  since_scan;
#endif
} tl_t;

static __thread tl_t tl;
static pthread_key_t  tl_key;
static pthread_once_t tl_once = PTHREAD_ONCE_INIT;

static void tl_exit(void *);
static void tl_make_key(void) { pthread_key_create(&tl_key, tl_exit); }

static inline tl_t *self(void)
{
    if (__builtin_expect(!tl.inited, 0)) {
        pthread_once(&tl_once, tl_make_key);
        pthread_setspecific(tl_key, &tl);              /* non-NULL value: tl_exit runs at thread exit */
        tl.inited = 1;
    }
    return &tl;
}

/* ---- arena ---- */

/* the address range of every chunk there can be, once; pages are only backed when touched */
static void reserve(void)
{
    size_t bytes = MEM_CHUNK_MAX * MEM_CHUNK_BYTES;
    char  *p = mmap(NULL, bytes + MEM_CHUNK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) die("cannot reserve the node arena (SP_ARENA_BITS)");
    char *a = (char *)(((uintptr_t)p + MEM_CHUNK_BYTES - 1) & ~(uintptr_t)(MEM_CHUNK_BYTES - 1));   /* aligned: see mem.h */
#if SP_FEAT_HUGEPAGE && defined(MADV_HUGEPAGE)
    madvise(a, bytes, MADV_HUGEPAGE);                          /* a hint only */
#endif
    mem_base = a;
}

/* caller holds mu; cut `want` nodes (at most) from the current chunk, starting a new one if needed */
static void carve(size_t want, tl_t *l)
{
    while (want--) {
        if (!chunk_left) {
            size_t id = mem_nchunks;
            if (id >= MEM_CHUNK_MAX) die("node arena exhausted (SP_ARENA_BITS)");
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
        SP_WR(n->next, l->cache);
        l->cache = n;
        l->ncache++;
    }
}

static void refill(tl_t *l)
{
    pthread_mutex_lock(&mu);
    while (l->ncache < BATCH && gfree) {
        node_t *n = gfree;
        gfree = n->next;
        SP_WR(n->next, l->cache);
        l->cache = n;
        l->ncache++;
    }
    if (!l->ncache) carve(BATCH, l);
    pthread_mutex_unlock(&mu);
}

/* push `count` nodes from the cache to the global pool */
static void spill(tl_t *l, unsigned count)
{
    pthread_mutex_lock(&mu);
    while (count-- && l->cache) {
        node_t *n = l->cache;
        l->cache = n->next;
        l->ncache--;
        SP_WR(n->next, gfree);
        gfree = n;
    }
    pthread_mutex_unlock(&mu);
}

node_t *node_alloc(void)
{
    tl_t *l = self();
    if (!l->cache) refill(l);
    node_t *n = l->cache;
    l->cache = n->next;
    l->ncache--;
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
static void arena_free(node_t *n)
{
    SP_ASSERT(!(n->ctrl & VL_WRITER));
    /* the fences' copies (tree/keys.h): past the grace period, nobody reads them; empty keys, never followed */
    const void *lo = sp_key_ptr(n->lo), *hi = sp_key_ptr(n->hi);
    sp_key_wr(n->lo, SP_KEY_MIN);
    sp_key_wr(n->hi, SP_KEY_MIN);
    free((void *)lo);
    free((void *)hi);
#if SP_CHECKS
    for (size_t i = 0; i < (SP_NODE_SIZE - SP_HDR) / 8; i++) SP_WR(n->body[i], 0xDEADDEADDEADDEADull);   /* heads, values, keys: nonsense; a pointer faults */
    SP_WR(n->num, 0xBAD);
#endif
    SP_WR(n->level, SP_LEVEL_DEAD);
    SP_WR(n->owner, 0);
    tl_t *l = self();
    SP_WR(n->next, l->cache);
    l->cache = n;
    l->ncache++;
    __atomic_fetch_sub(&live, 1, __ATOMIC_RELAXED);
    if (l->ncache > CACHE_MAX) spill(l, BATCH);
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

/* ---- EBR machinery: epochs, thread slots, deferred frees ---- */

#if SP_FEAT_EBR

ebr_slot_t *ebr_register(void)
{
    (void)self();                                      /* make sure the exit hook is armed */
    for (unsigned i = 0; i < SP_MAX_THREADS; i++) {
        uint32_t zero = 0;
        if (__atomic_compare_exchange_n(&slots[i].used, &zero, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            unsigned hi = __atomic_load_n(&slots_hi, __ATOMIC_RELAXED);
            while (hi < i + 1 && !__atomic_compare_exchange_n(&slots_hi, &hi, i + 1, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                ;
            ebr_my_slot = &slots[i];
            return ebr_my_slot;
        }
    }
    die("more than SP_MAX_THREADS threads use the index");
    return NULL;
}

static void free_list(node_t *n)
{
    while (n) {
        node_t *nx = n->next;
        arena_free(n);
        n = nx;
    }
}

static void free_garbage(garb_t *g)
{
    while (g) {
        garb_t *nx = g->next;
        g->fn(g->p);
        free(g);
        g = nx;
    }
}

/* move G from e to e+1 if every thread inside an operation entered in e */
static void try_advance(void)
{
    uint64_t e  = __atomic_load_n(&ebr_epoch, __ATOMIC_SEQ_CST);
    unsigned hi = __atomic_load_n(&slots_hi, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < hi; i++) {
        uint64_t s = __atomic_load_n(&slots[i].state, __ATOMIC_SEQ_CST);
        if ((s & 1) && (s >> 1) != e) return;
    }
    __atomic_compare_exchange_n(&ebr_epoch, &e, e + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

static void adopt_orphans(uint64_t g)
{
    if (!__atomic_load_n(&orphan_count, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&mu);
    orphan_t *keep = NULL, *o = orphans;
    orphans = NULL;
    node_t  *ready_nodes = NULL;
    garb_t  *ready_garb = NULL;
    while (o) {
        orphan_t *nx = o->next;
        if (o->ep + 2 <= g) {
            if (o->nodes) {                            /* splice the bucket onto the ready list */
                node_t *tail = o->nodes;
                while (tail->next) tail = tail->next;
                tail->next = ready_nodes;
                ready_nodes = o->nodes;
            }
            if (o->garbage) {
                garb_t *tail = o->garbage;
                while (tail->next) tail = tail->next;
                tail->next = ready_garb;
                ready_garb = o->garbage;
            }
            __atomic_fetch_sub(&orphan_count, 1, __ATOMIC_RELAXED);
            free(o);
        } else {
            o->next = keep;
            keep = o;
        }
        o = nx;
    }
    orphans = keep;
    pthread_mutex_unlock(&mu);
    free_list(ready_nodes);
    free_garbage(ready_garb);
}

static void reclaim(tl_t *l)
{
    try_advance();
    uint64_t g = __atomic_load_n(&ebr_epoch, __ATOMIC_SEQ_CST);
    for (int b = 0; b < 3; b++) {
        if (l->limbo[b].head && l->limbo[b].ep + 2 <= g) {
            node_t *h = l->limbo[b].head;
            l->limbo[b].head = NULL;
            free_list(h);
        }
        if (l->garbage[b].head && l->garbage[b].ep + 2 <= g) {
            garb_t *h = l->garbage[b].head;
            l->garbage[b].head = NULL;
            free_garbage(h);
        }
    }
    adopt_orphans(g);
}

static inline void scan_tick(tl_t *l)
{
    if (++l->since_scan >= SP_EBR_SCAN) {
        l->since_scan = 0;
        reclaim(l);
    }
}

/* the epoch to stamp a retirement with; an RMW, so the unlinking stores before it are released to whoever later reads the epoch */
static inline uint64_t retire_epoch(void) { return __atomic_fetch_add(&ebr_epoch, 0, __ATOMIC_SEQ_CST); }

void ebr_retire(void *p, void (*fn)(void *))
{
    garb_t *r = malloc(sizeof *r);
    if (!r) die("out of memory");
    r->p  = p;
    r->fn = fn;
    tl_t *l = self();
    uint64_t e = retire_epoch();
    gbucket_t *b = &l->garbage[e % 3];
    if (b->head && b->ep != e) {                       /* older by a multiple of 3 epochs: long safe */
        garb_t *h = b->head;
        b->head = NULL;
        free_garbage(h);
    }
    r->next = b->head;
    b->head = r;
    b->ep   = e;
    scan_tick(l);
}

/* thread exit: hand the buckets to whoever reclaims next, release the slot */
static void ebr_thread_exit(tl_t *l)
{
    for (int b = 0; b < 3; b++) {
        if (!l->limbo[b].head && !l->garbage[b].head) continue;
        for (int kind = 0; kind < 2; kind++) {
            orphan_t *o = calloc(1, sizeof *o);
            if (!o) die("out of memory");
            if (kind == 0) {
                if (!l->limbo[b].head) { free(o); continue; }
                o->nodes = l->limbo[b].head;
                o->ep    = l->limbo[b].ep;
                l->limbo[b].head = NULL;
            } else {
                if (!l->garbage[b].head) { free(o); continue; }
                o->garbage = l->garbage[b].head;
                o->ep      = l->garbage[b].ep;
                l->garbage[b].head = NULL;
            }
            pthread_mutex_lock(&mu);
            o->next = orphans;
            orphans = o;
            pthread_mutex_unlock(&mu);
            __atomic_fetch_add(&orphan_count, 1, __ATOMIC_RELAXED);
        }
    }
    if (ebr_my_slot) {
        __atomic_store_n(&ebr_my_slot->state, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&ebr_my_slot->used, 0, __ATOMIC_RELEASE);
        ebr_my_slot = NULL;
    }
}

#endif  /* SP_FEAT_EBR */

/* ---- what happens to an unlinked node (SP_RECLAIM) ---- */

void node_retire(node_t *n)
{
#if SP_RECLAIM == SP_RECLAIM_EBR
    tl_t *l = self();
    uint64_t e = retire_epoch();
    limbo_t *b = &l->limbo[e % 3];
    if (b->head && b->ep != e) {
        node_t *h = b->head;
        b->head = NULL;
        free_list(h);
    }
    SP_WR(n->next, b->head);
    b->head = n;
    b->ep   = e;
    scan_tick(l);
#elif SP_RECLAIM == SP_RECLAIM_PARK
    pthread_mutex_lock(&mu);
    SP_WR(n->next, parked);
    parked = n;
    pthread_mutex_unlock(&mu);
#else  /* IMMEDIATE: the version protocol makes stale readers harmless */
    arena_free(n);
#endif
}

void ebr_quiesce(void)
{
#if SP_FEAT_EBR
    tl_t *l = self();
    for (int i = 0; i < 3; i++) try_advance();
    reclaim(l);
#endif
#if SP_RECLAIM == SP_RECLAIM_PARK
    pthread_mutex_lock(&mu);
    node_t *h = parked;
    parked = NULL;
    pthread_mutex_unlock(&mu);
    while (h) {
        node_t *nx = h->next;
        arena_free(h);
        h = nx;
    }
#endif
}

static void tl_exit(void *p)
{
    tl_t *l = p;
#if SP_FEAT_EBR
    ebr_thread_exit(l);
#endif
    spill(l, l->ncache);
    l->inited = 0;
}
