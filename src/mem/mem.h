/*
 * mem.h -- node memory: a type-stable arena and epoch-based reclamation (EBR).
 *
 * Arena. Every node is SP_NODE_SIZE bytes carved from large chunks that are
 * never returned to the system, so a node address stays a node address for the
 * life of the process. A freed node is recycled as another node (possibly of
 * another index, level or key range). Two consequences the tree relies on:
 *   - a stale pointer never faults, and reads through it only return garbage
 *     that version validation rejects;
 *   - `ctrl` is never reset: a recycled node continues its version count, so a
 *     version seen before the recycling can never be seen again.
 * The arena hands out at most 2^SP_ARENA_BITS nodes (this bounds SP_MAX_HEIGHT,
 * see node.h) and aborts when that runs out. Each thread keeps a small cache of
 * free nodes, so the global lock is taken once per batch.
 *
 * EBR. A node that was unlinked from the tree cannot be freed at once: an
 * operation that started earlier may still be reading it. Every public
 * operation runs between ebr_enter() and ebr_exit(). The global epoch G
 * advances only when every thread that is inside an operation has entered in G,
 * so when G reaches E+2 every operation that could have seen a node retired in
 * epoch E has finished, and the node goes back to the arena. Retired nodes wait
 * in per-thread limbo buckets (one per epoch mod 3), so retire is a list push.
 *
 * Memory ordering: the slot and epoch accesses are all seq_cst (no standalone
 * fences, which keeps ThreadSanitizer useful). ebr_enter pays one locked store;
 * that is the price of a reader-side guarantee that needs no further work.
 * (An asymmetric version -- relaxed store here, membarrier() in the reclaimer --
 * was measured on 2026-10-02 and 2026-10-03 and gained nothing measurable at 1 to
 * 16 threads: the store is what costs, not its fence.)
 *
 * Pins. sp_pin is an enter the user holds (ebr_pin), and pins nest. While a thread is pinned
 * (EBR_PINNED), its operations neither enter nor exit: the pin's enter protects them.
 *
 * Work at exit. A retire inside an operation may come under node locks, and a lock is held for well
 * under a microsecond (base/lock.h). So there it only queues. Freeing a bucket whose grace period is
 * over, and the attempt every SP_EBR_SCAN retires to advance the epoch and reclaim, wait for the
 * operation's exit (EBR_RECLAIM). An old bucket that a new retire falls into meanwhile takes the new
 * epoch, so it is freed later, which is safe.
 *
 * Records. A record from sp_retire is freed by the user's function, which may be slow or call signpost
 * itself. So it runs only while its thread is outside: a record whose grace period is over waits
 * (EBR_READY) until the end of ebr_exit or ebr_unpin, sp_retire outside an operation, ebr_quiesce, or
 * thread exit.
 *
 * Rules
 *   node_alloc    returns a private node: unlocked, level SP_LEVEL_DEAD, owner 0,
 *                 num 0. The caller node_init()s it.
 *   node_release  return a node that was NEVER published (e.g. a spare from a
 *                 retried split). It must be unlocked.
 *   node_retire   hand over a node that was unlinked from the tree. The caller
 *                 must be inside an operation (between enter and exit), must
 *                 hold the node's lock-word consistent (unlocked or about to
 *                 be), and never touches it afterwards.
 *   ebr_quiesce   no operation is in flight anywhere: reclaim everything retired
 *                 by exited threads and by the caller. Live threads' limbo
 *                 buckets are only drained by those threads.
 */
#ifndef SP_MEM_H
#define SP_MEM_H

#include <stddef.h>
#include <stdint.h>
#include "node/node.h"

node_t *node_alloc(void);
void    node_release(node_t *n);
void    node_retire(node_t *n);
void    ebr_quiesce(void);
node_t *mem_node_at(size_t i);      /* i-th node ever carved (any state), NULL if i >= carved */

/*
 * Node numbers. A node can be named by a number of SP_ARENA_BITS bits (0 = none),
 * which is what compact structures such as hint tables store. Memory comes in
 * chunks of MEM_CHUNK_BYTES, each at an address that is a multiple of its own
 * size, so the chunk of any node is found by masking the address. The chunks lie
 * one after the other in a range reserved up front (address space only, filled
 * as chunks are carved), so a number turns into an address by arithmetic. Slot 0
 * of a chunk holds the chunk's header (its number); the nodes are slots
 * 1 .. MEM_CHUNK_NODES-1, and
 *
 *     number = chunk_number * MEM_CHUNK_NODES + slot
 *
 * which makes number 0 (chunk 0, slot 0) unused, free to mean "no node".
 *   node_index(n)        n must be a node from node_alloc (anything else is a caller bug)
 *   node_from_index(i)   i may be ANY value, garbage included: a number that names no
 *                        node gives NULL. It may name a node that is free or dead, or
 *                        one not carved yet (zeros). Only once a node was allocated.
 */
#define MEM_CHUNK_BYTES  ((size_t)1 << 21)   /* 2 MB: one huge page (SP_FEAT_HUGEPAGE) */
#define MEM_CHUNK_NODES  (MEM_CHUNK_BYTES / SP_NODE_SIZE)
#define MEM_CHUNK_MAX    (((size_t)1 << SP_ARENA_BITS) / MEM_CHUNK_NODES)
#define MEM_CHUNK_MAGIC  0x5349474e504f5354ull

_Static_assert(SP_NODE_SIZE <= 65536, "SP_NODE_SIZE too large for the arena chunk size");
_Static_assert(MEM_CHUNK_MAX >= 1, "SP_ARENA_BITS too small for one chunk");

typedef struct { uint64_t magic; uint32_t id; } mem_chunk_hdr_t;

extern char  *mem_chunks[MEM_CHUNK_MAX];
extern size_t mem_nchunks;
extern char  *mem_base;     /* chunk i is at mem_base + i * MEM_CHUNK_BYTES: one reserved range (arena.c) */

static inline uint32_t node_index(const node_t *n)
{
    uintptr_t a = (uintptr_t)n;
    const mem_chunk_hdr_t *c = (const mem_chunk_hdr_t *)(a & ~(uintptr_t)(MEM_CHUNK_BYTES - 1));
    SP_ASSERT(c->magic == MEM_CHUNK_MAGIC);
    return (uint32_t)(c->id * MEM_CHUNK_NODES + (a & (MEM_CHUNK_BYTES - 1)) / SP_NODE_SIZE);
}

static inline node_t *node_from_index(uint64_t i)
{
    /* chunks are consecutive, so number i is at mem_base + i * SP_NODE_SIZE: no load of mem_chunks[] on the
       way from a hint entry to its node. Any number below 2^SP_ARENA_BITS is in the reserved range, which is
       readable whole (arena.c): a chunk not carved yet reads as zeros, a node no tree owns, so the number need
       not be checked against mem_nchunks. */
    if (i % MEM_CHUNK_NODES == 0 || i >= (uint64_t)1 << SP_ARENA_BITS) return NULL;
    return (node_t *)(mem_base + i * SP_NODE_SIZE);
}

typedef struct {
    size_t carved;     /* nodes cut from chunks so far */
    size_t live;       /* nodes handed out by node_alloc and not yet given back to the arena */
} mem_stats_t;
void mem_stats(mem_stats_t *st);

/* one per thread, on its own cache line. state: 0 = outside an operation, else (epoch << 1) | 1 */
typedef struct {
    uint64_t state;
    uint32_t used;     /* slot claimed by a thread */
    char     pad[SP_CACHE_LINE - sizeof(uint64_t) - sizeof(uint32_t)];
} ebr_slot_t;

/* Defer `fn(p)` until no operation that was running now can still hold `p`.
   For memory that is not a node (nodes have node_retire). The caller need not be inside an operation.
   fn runs outside any operation of this thread ("Work at exit"), but it must only free. */
void ebr_retire(void *p, void (*fn)(void *));
/* the same for `fn(val)`: a value that names memory (sp_retire's records). fn runs outside ("Records") */
void ebr_retire_val(uint64_t val, void (*fn)(uint64_t));

extern uint64_t           ebr_epoch;
extern __thread ebr_slot_t *ebr_my_slot;
/* what an exit must look at, one word so that the common exit tests once */
enum { EBR_PINNED  = 1,     /* inside sp_pin: operations neither enter nor exit */
       EBR_READY   = 2,     /* records past their grace period wait to be freed ("Records") */
       EBR_RECLAIM = 4 };   /* frees or a reclaim wait for the exit ("Work at exit") */
extern __thread unsigned    ebr_attn;
ebr_slot_t *ebr_register(void);
void        ebr_exit_slow(void);
void        ebr_pin(void);
void        ebr_unpin(void);

/* inside an operation or a pin: this thread's slot holds an epoch (only this thread writes it) */
static inline int ebr_inside(void)
{
    return ebr_my_slot && (__atomic_load_n(&ebr_my_slot->state, __ATOMIC_RELAXED) & 1);
}

static inline void ebr_enter(void)
{
    if (__builtin_expect(ebr_attn & EBR_PINNED, 0)) return;   /* the pin's enter protects this operation too */
    ebr_slot_t *s = ebr_my_slot ? ebr_my_slot : ebr_register();
    SP_ASSERT(!(s->state & 1));                       /* operations do not nest */
    uint64_t e = __atomic_load_n(&ebr_epoch, __ATOMIC_SEQ_CST);
    for (;;) {
        __atomic_store_n(&s->state, (e << 1) | 1, __ATOMIC_SEQ_CST);
        uint64_t g = __atomic_load_n(&ebr_epoch, __ATOMIC_SEQ_CST);
        if (g == e) return;                            /* published before the epoch moved on */
        e = g;
    }
}

static inline void ebr_exit(void)
{
    if (__builtin_expect(ebr_attn != 0, 0)) {
        ebr_exit_slow();
        return;
    }
    __atomic_store_n(&ebr_my_slot->state, 0, __ATOMIC_RELEASE);
}

#endif
