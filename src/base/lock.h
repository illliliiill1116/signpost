/*
 * lock.h -- optimistic version lock (a seqlock word that also serves as a mutex).
 *
 * One 64-bit word per node:
 *
 *     bit 0        = 1 while a writer holds the node
 *     bits 63..1   = version, +1 on every unlock  (so word += 1 flips bit 0 back and
 *                    bumps the version in one step: 0b...10 -> lock -> 0b...11 -> unlock -> 0b...100)
 *
 * The word takes every value at most once per unlock, so "the word still equals
 * what I read" proves that no writer has started or finished since.
 *
 * Reader protocol (never writes shared memory):
 *
 *     v = vl_load(&n->ctrl);            // a locked v is useless: retry or restart
 *     ... read node fields (SP_RD) ...
 *     if (!vl_valid(&n->ctrl, v)) ...   // fields may be torn: discard everything read
 *
 * Writer protocol, either
 *     vl_upgrade(&n->ctrl, v)           // "lock it iff nobody touched it since I read v"
 * or  vl_lock(&n->ctrl)                 // blind lock, when there is no version to go by
 * then plain SP_WR stores, then vl_unlock.
 *
 * Why the orderings are what they are. The data fields are ordinary relaxed
 * atomics, so all ordering between data and version comes from here.
 *
 *   vl_load    ACQUIRE load.  Pairs with the RELEASE in vl_unlock: if we read the
 *              version written by unlock #k, we also see every data store made
 *              before that unlock. Later data loads cannot move above it.
 *
 *   vl_valid   ACQUIRE *fence*, then a relaxed load.  The data loads must be
 *              finished before the validating load looks at the word. An
 *              acquire *load* would not give that: acquire only stops LATER
 *              operations from moving earlier, and lets the earlier data loads
 *              sink below it -- harmless on x86, a real torn-read bug on ARM/POWER.
 *              The fence orders all earlier loads before all later loads.
 *
 *   vl_upgrade CAS with ACQ_REL on success, then a RELEASE fence.  The acquire
 *              half keeps our reads/writes of node data after taking the lock
 *              (and, symmetric with vl_load, pairs with the previous unlock).
 *              The release half keeps the data loads made BEFORE the upgrade
 *              from sinking below it: a writer that read `num` and then
 *              upgrades relies on "the CAS succeeded" to mean "what I read was
 *              current", exactly as vl_valid does for a reader.
 *              The release fence is the writer half of a seqlock: the lock-bit
 *              store must become visible BEFORE any data store that follows, or
 *              a reader could see new data yet validate against the old, still
 *              unlocked word. The CAS's own acquire does not order its store
 *              against later stores; the fence does. (x86: both are free.)
 *              Failure is RELAXED: nothing was acquired, the caller restarts.
 *
 *   vl_unlock  RELEASE store of word+1.  All data stores happen-before the new
 *              version is observable. The read of the word is relaxed and
 *              non-atomic in effect: only the lock holder writes it.
 */
#ifndef SP_LOCK_H
#define SP_LOCK_H

#include <stdint.h>
#include "base/util.h"

typedef uint64_t vlock_t;

/*
 * ThreadSanitizer does not model standalone fences (gcc rejects them under
 * -fsanitize=thread), so the tsan build drops them. What tsan then checks is
 * that no PLAIN (non-atomic) access to node data races with a writer -- which
 * is exactly what the SP_RD/SP_WR discipline is for. The fence ordering itself
 * is checked by test/model-checking/version_lock.c under GenMC, on every
 * execution the C11 and IMM models allow: each fence dropped is caught there
 * (and passes on x86's TSO), not by tsan.
 */
#if defined(__SANITIZE_THREAD__)
#  define VL_FENCE(order) ((void)0)
#else
#  define VL_FENCE(order) __atomic_thread_fence(order)
#endif

#define VL_WRITER ((uint64_t)1)

/*
 * Backoff bounds for the spinning paths, in SP_CPU_RELAX() iterations. A pause is long on recent cores
 * (~21 ns on Zen 5, ~40 cycles and up on Intel since Skylake), and the lock most waits are for is held
 * for one leaf insert or a few moved entries, so the first waits are short. Measured on
 * YCSB A, whose hottest key takes 12% of the operations: 64..1024 -> 4..256 gave +9% at 8 threads,
 * +7% at 16 (2026-10-03).
 *
 * A wait that outlasts VL_SPIN_YIELD pauses (~50 us) yields the core instead. Locks are held for well
 * under a microsecond, so a wait that long means the holder was preempted, which happens when there are
 * more threads than cores. Spinning on would burn the rest of the waiter's time slice while the holder
 * waits for a core.
 */
#ifndef VL_BACKOFF_MIN
#define VL_BACKOFF_MIN 4
#endif
#ifndef VL_BACKOFF_MAX
#define VL_BACKOFF_MAX 256
#endif
#ifndef VL_SPIN_YIELD
#define VL_SPIN_YIELD 2048
#endif

/*
 * SP_FEAT_NOISE (config.h): one step in 8 pauses, mostly for up to 127 pauses, one in 64 of those for
 * 4096 (microseconds: long enough for another thread to run a whole operation or a split).
 */
static inline void vl_noise(void)
{
#if SP_FEAT_NOISE
    static __thread uint64_t state;
    if (!state) state = (uint64_t)(uintptr_t)&state | 1;   /* a different start in every thread */
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    if (state % 8) return;
    unsigned pauses = (state >> 32) % 64 ? (unsigned)(state >> 40) % 128 : 4096;
    for (unsigned i = 0; i < pauses; i++) SP_CPU_RELAX();
#endif
}

static inline uint64_t vl_load(vlock_t *l)
{
    vl_noise();
    return __atomic_load_n(l, __ATOMIC_ACQUIRE);
}

/* true iff nothing read since vl_load returned `v` can have been torn */
static inline int vl_valid(vlock_t *l, uint64_t v)
{
    if (v & VL_WRITER)
        return 0;
    vl_noise();
    VL_FENCE(__ATOMIC_ACQUIRE);
    return __atomic_load_n(l, __ATOMIC_RELAXED) == v;
}

/* optimistic read -> write lock, iff the word still equals `v`; 1 = now locked */
static inline int vl_upgrade(vlock_t *l, uint64_t v)
{
    if (v & VL_WRITER)
        return 0;
    if (!__atomic_compare_exchange_n(l, &v, v | VL_WRITER, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return 0;
    VL_FENCE(__ATOMIC_RELEASE);
    vl_noise();
    return 1;
}

/* one step of a wait from *b = VL_BACKOFF_MIN: pauses that double up to the bound, then a yield */
static inline void vl_backoff(int *b)
{
    if (*b >= VL_SPIN_YIELD) {
        SP_YIELD();
        return;
    }
    int pauses = *b < VL_BACKOFF_MAX ? *b : VL_BACKOFF_MAX;
    for (int i = 0; i < pauses; i++)
        SP_CPU_RELAX();
    *b += pauses;   /* the pauses so far, plus VL_BACKOFF_MIN */
}

/* one step of a spin from *n = 0: a pause, and past VL_SPIN_YIELD steps a yield */
static inline void vl_spin(unsigned *n)
{
    if (SP_LIKELY(++*n < VL_SPIN_YIELD))
        SP_CPU_RELAX();
    else
        SP_YIELD();
}

/* spin until the lock bit is clear (call before retrying from a fresh version) */
static inline void vl_wait(vlock_t *l)
{
    int b = VL_BACKOFF_MIN;
    while (__atomic_load_n(l, __ATOMIC_RELAXED) & VL_WRITER)
        vl_backoff(&b);
}

/* blind lock: for the few places that have no version to upgrade */
static inline void vl_lock(vlock_t *l)
{
    int b = VL_BACKOFF_MIN;
    while (!vl_upgrade(l, __atomic_load_n(l, __ATOMIC_RELAXED)))
        vl_backoff(&b);
}

static inline void vl_unlock(vlock_t *l)
{
    uint64_t v = __atomic_load_n(l, __ATOMIC_RELAXED);
    SP_ASSERT(v & VL_WRITER);
    vl_noise();
    __atomic_store_n(l, v + 1, __ATOMIC_RELEASE);
}

/* the word vl_unlock leaves after vl_upgrade(l, v): for a writer that reads on as a reader of what it wrote */
static inline uint64_t vl_unlocked(uint64_t v) { return (v | VL_WRITER) + 1; }

/*
 * Give the lock back WITHOUT bumping the version, restoring `v` (the value
 * vl_upgrade was given). Only legal if the node was not modified: readers that
 * validated across the lock/abort window saw nothing change, and they would be
 * right. Saves needless restarts when a multi-node lock attempt fails half way.
 * The one modification allowed: single atomic stores that change no key, count
 * or position; a reader sees each such word old or new, and everything else as
 * it was. (Updates of values once used this, as Masstree does; they now take a
 * leaf's update lock and leave the version alone: node/layout.h.)
 */
static inline void vl_abort(vlock_t *l, uint64_t v)
{
    SP_ASSERT(__atomic_load_n(l, __ATOMIC_RELAXED) == (v | VL_WRITER));
    vl_noise();
    __atomic_store_n(l, v, __ATOMIC_RELEASE);
}

#endif
