/* ebr.c -- epoch-based reclamation: thread slots, the epoch, deferred frees (mem.h, "EBR") */
#include <pthread.h>
#include <stdlib.h>
#include "mem/internal.h"

uint64_t           ebr_epoch = 2;
__thread ebr_slot_t *ebr_my_slot;
__thread unsigned    ebr_attn;
static __thread garb_t  *ebr_ready;                       /* records past their grace period (mem.h, "Records") */
static __thread unsigned pin_depth;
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
        node_t *next = n->next;
        arena_free(n);
        n = next;
    }
}

/* past their grace period: the tree's own garbage freed now, records moved to ebr_ready (mem.h, "Records") */
static void free_garbage(garb_t *item)
{
    while (item) {
        garb_t *next = item->next;
        if (item->val_fn) {
            item->next = ebr_ready;
            ebr_ready  = item;
            ebr_attn  |= EBR_READY;
        } else {
            item->fn((void *)(uintptr_t)item->arg);
            free(item);
        }
        item = next;
    }
}

/* outside: the user's functions may call signpost, which may leave more records ready */
static void free_ready(void)
{
    SP_ASSERT(!ebr_inside());
    while (ebr_ready) {
        garb_t *item = ebr_ready;
        ebr_ready = NULL;
        ebr_attn &= ~(unsigned)EBR_READY;
        while (item) {
            garb_t *next = item->next;
            item->val_fn(item->arg);
            free(item);
            item = next;
        }
    }
}

static void reclaim(tl_t *local);

void ebr_exit_slow(void)
{
    if (ebr_attn & EBR_PINNED) return;
    __atomic_store_n(&ebr_my_slot->state, 0, __ATOMIC_RELEASE);
    if (ebr_attn & EBR_RECLAIM) {
        ebr_attn &= ~(unsigned)EBR_RECLAIM;
        reclaim(self());
    }
    free_ready();
}

void ebr_pin(void)
{
    if (pin_depth++) return;
    ebr_enter();
    ebr_attn |= EBR_PINNED;
}

void ebr_unpin(void)
{
    if (!pin_depth || --pin_depth) return;
    ebr_attn &= ~(unsigned)EBR_PINNED;
    ebr_exit();
}

/*
 * Move the global epoch from e to e+1 if every thread inside an operation entered in e.
 *
 *     epoch       e-1          e            e+1          e+2
 *     retired     |--- X ---|                              X retired in epoch e-1 ...
 *     operations      |---------|                          ... by now no operation that began
 *                                  every one still running entered in e or later: X is unreachable
 * A bucket retired in epoch r is freed once the global epoch is r + 2.
 */
static void try_advance(void)
{
    uint64_t epoch = __atomic_load_n(&ebr_epoch, __ATOMIC_SEQ_CST);
    unsigned hi    = __atomic_load_n(&slots_hi, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < hi; i++) {
        uint64_t state = __atomic_load_n(&slots[i].state, __ATOMIC_SEQ_CST);
        if ((state & 1) && (state >> 1) != epoch) return;   /* inside an operation that entered earlier */
    }
    __atomic_compare_exchange_n(&ebr_epoch, &epoch, epoch + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

/* free the buckets exited threads left, once they are old enough at global epoch `now` */
static void adopt_orphans(uint64_t now)
{
    if (!__atomic_load_n(&orphan_count, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&orphan_mu);
    orphan_t *keep = NULL, *o = orphans;
    orphans = NULL;
    node_t  *ready_nodes = NULL;
    garb_t  *ready_garb = NULL;
    while (o) {
        orphan_t *next = o->next;
        if (o->ep + 2 <= now) {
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
        o = next;
    }
    orphans = keep;
    pthread_mutex_unlock(&orphan_mu);
    free_list(ready_nodes);
    free_garbage(ready_garb);
}

static void reclaim(tl_t *local)
{
    try_advance();
    uint64_t now = __atomic_load_n(&ebr_epoch, __ATOMIC_SEQ_CST);
    for (int bucket = 0; bucket < 3; bucket++) {
        if (local->limbo[bucket].head && local->limbo[bucket].ep + 2 <= now) {
            node_t *nodes = local->limbo[bucket].head;
            local->limbo[bucket].head = NULL;
            free_list(nodes);
        }
        if (local->garbage[bucket].head && local->garbage[bucket].ep + 2 <= now) {
            garb_t *items = local->garbage[bucket].head;
            local->garbage[bucket].head = NULL;
            free_garbage(items);
        }
    }
    adopt_orphans(now);
}

/* the work a retire may do: now when outside, at the exit when inside (mem.h, "Work at exit") */
static inline int defer_work(void)
{
    if (!ebr_inside()) return 0;
    ebr_attn |= EBR_RECLAIM;
    return 1;
}

static inline void scan_tick(tl_t *local)
{
    if (++local->since_scan >= SP_EBR_SCAN) {
        local->since_scan = 0;
        if (!defer_work()) reclaim(local);
    }
}

/* the epoch to stamp a retirement with; an RMW, so the unlinking stores before it are released to whoever later reads the epoch */
static inline uint64_t retire_epoch(void) { return __atomic_fetch_add(&ebr_epoch, 0, __ATOMIC_SEQ_CST); }

static void retire_item(garb_t *item)
{
    tl_t     *local  = self();
    uint64_t  epoch  = retire_epoch();
    gbucket_t *bucket = &local->garbage[epoch % 3];
    if (bucket->head && bucket->ep != epoch && !defer_work()) {   /* older by a multiple of 3 epochs: long safe */
        garb_t *items = bucket->head;
        bucket->head = NULL;
        free_garbage(items);
    }
    item->next   = bucket->head;
    bucket->head = item;
    bucket->ep   = epoch;
    scan_tick(local);
}

void ebr_retire(void *p, void (*fn)(void *))
{
    garb_t *item = malloc(sizeof *item);
    if (!item) mem_die("out of memory");
    *item = (garb_t){.arg = (uintptr_t)p, .fn = fn};
    retire_item(item);
}

void ebr_retire_val(uint64_t val, void (*fn)(uint64_t))
{
    garb_t *item = malloc(sizeof *item);
    if (!item) mem_die("out of memory");
    *item = (garb_t){.arg = val, .val_fn = fn};
    retire_item(item);
    if (ebr_ready && !ebr_inside()) free_ready();
}

/* a bucket of an exiting thread (nodes or garbage), for whoever reclaims next */
static void orphan(node_t *nodes, garb_t *garbage, uint64_t ep)
{
    orphan_t *o = calloc(1, sizeof *o);
    if (!o) mem_die("out of memory");
    o->nodes   = nodes;
    o->garbage = garbage;
    o->ep      = ep;
    pthread_mutex_lock(&orphan_mu);
    o->next = orphans;
    orphans = o;
    pthread_mutex_unlock(&orphan_mu);
    __atomic_fetch_add(&orphan_count, 1, __ATOMIC_RELAXED);
}

/* thread exit: hand the buckets to whoever reclaims next, release the slot */
void ebr_thread_exit(tl_t *local)
{
    if (!ebr_inside()) free_ready();
    if (ebr_ready) orphan(NULL, ebr_ready, 0);         /* it exits pinned: past their grace period, for anyone */
    ebr_ready = NULL;
    ebr_attn  = 0;
    pin_depth = 0;
    for (int bucket = 0; bucket < 3; bucket++) {
        if (local->limbo[bucket].head)   orphan(local->limbo[bucket].head, NULL, local->limbo[bucket].ep);
        if (local->garbage[bucket].head) orphan(NULL, local->garbage[bucket].head, local->garbage[bucket].ep);
        local->limbo[bucket].head   = NULL;
        local->garbage[bucket].head = NULL;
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
    tl_t    *local  = self();
    uint64_t epoch  = retire_epoch();
    limbo_t *bucket = &local->limbo[epoch % 3];
    if (bucket->head && bucket->ep != epoch && !defer_work()) {   /* older by a multiple of 3 epochs: long safe */
        node_t *nodes = bucket->head;
        bucket->head = NULL;
        free_list(nodes);
    }
    SP_WR(n->next, bucket->head);
    bucket->head = n;
    bucket->ep   = epoch;
    scan_tick(local);
}

void ebr_quiesce(void)
{
    tl_t *local = self();
    for (int i = 0; i < 3; i++) try_advance();
    reclaim(local);
    if (!ebr_inside()) free_ready();
}
