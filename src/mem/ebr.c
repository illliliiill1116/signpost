/* ebr.c -- epoch-based reclamation: thread slots, the epoch, deferred frees (mem.h, "EBR") */
#include <pthread.h>
#include <stdlib.h>
#include "mem/internal.h"

uint64_t           ebr_epoch = 2;
__thread ebr_slot_t *ebr_my_slot;
static ebr_slot_t  slots[SP_MAX_THREADS] __attribute__((aligned(SP_CACHE_LINE)));
static unsigned    slots_hi;                               /* atomic: 1 + highest slot index ever claimed */

/* what a thread leaves behind when it exits: one bucket of one kind */
typedef struct orphan {
    struct orphan *next;
    node_t        *nodes;      /* either this ... */
    garb_t        *garbage;    /* ... or this */
    uint64_t       ep;
} orphan_t;
static pthread_mutex_t orphan_mu = PTHREAD_MUTEX_INITIALIZER;
static orphan_t *orphans;                                 /* under orphan_mu */
static size_t    orphan_count;                            /* atomic hint: skip the lock when 0 */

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
    mem_die("more than SP_MAX_THREADS threads use the index");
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
    pthread_mutex_lock(&orphan_mu);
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
    pthread_mutex_unlock(&orphan_mu);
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
    if (!r) mem_die("out of memory");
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
void ebr_thread_exit(tl_t *l)
{
    for (int b = 0; b < 3; b++) {
        if (!l->limbo[b].head && !l->garbage[b].head) continue;
        for (int kind = 0; kind < 2; kind++) {
            orphan_t *o = calloc(1, sizeof *o);
            if (!o) mem_die("out of memory");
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
            pthread_mutex_lock(&orphan_mu);
            o->next = orphans;
            orphans = o;
            pthread_mutex_unlock(&orphan_mu);
            __atomic_fetch_add(&orphan_count, 1, __ATOMIC_RELAXED);
        }
    }
    if (ebr_my_slot) {
        __atomic_store_n(&ebr_my_slot->state, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&ebr_my_slot->used, 0, __ATOMIC_RELEASE);
        ebr_my_slot = NULL;
    }
}

/* ---- an unlinked node: freed through EBR ---- */

void node_retire(node_t *n)
{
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
}

void ebr_quiesce(void)
{
    tl_t *l = self();
    for (int i = 0; i < 3; i++) try_advance();
    reclaim(l);
}
