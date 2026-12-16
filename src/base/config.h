/*
 * config.h -- every compile-time knob of the index lives here, and nowhere else.
 *
 * Convention (do not deviate):
 *
 *   - A feature switch is spelled SP_FEAT_<NAME> and is always defined, to 0 or 1.
 *     Declare it as
 *
 *         #ifndef SP_FEAT_X
 *         #define SP_FEAT_X 1
 *         #endif
 *
 *     and test it with `#if SP_FEAT_X`, never `#ifdef`. `-DSP_FEAT_X=0` then
 *     really turns it off, and -Wundef (see the Makefile) turns a misspelt
 *     name into a build error instead of a silent 0.
 *
 *   - A numeric parameter is spelled SP_<NAME>, has a default here and is
 *     range-checked by a _Static_assert in this file. Constants that depend on
 *     each other are derived from ONE macro, or asserted against each other, so
 *     an unsafe combination fails to compile instead of corrupting memory.
 *
 *   - Macros only select and configure. Logic lives in static inline functions,
 *     so it can be stepped through in a debugger and type-checked.
 *
 * Tree height is not a parameter: it grows by root splits and its bound is
 * derived in node.h from SP_NODE_SIZE and SP_ARENA_BITS.
 *
 * Switches / parameters defined so far:
 *
 *   SP_CHECKS       1  internal assertions (SP_ASSERT); default: on unless NDEBUG
 *   SP_HINT         SP_HINT_ZLOC which hint model sits in front of the tree (hint.h)
 *   SP_HINT_MAX_HOPS 3  leaves a hint landing may walk right before giving up
 *   SP_ZLOC_*            zloc model: T 4 (leaf starts in a bucket that make it a table of its own), BPL 2
 *                        (buckets per leaf start), MAXDEPTH 8 (table levels below the top), MIN_LEAVES 64
 *                        (smallest tree that gets a hierarchy), DEEPEN_CAP 1024 (leaves one deepen / refit
 *                        walk covers), SET_CAP 64 (entries a split or unlink rewrites under its locks),
 *                        RELAY_STEP 256 entries per relay step, RELAY_EVERY 8 (one hit in 8 takes a step),
 *                        LENS_ROOM 4 bytes of the common key prefix kept in the projections;
 *                        SP_ZLOC_OFF 0 (mechanisms turned off, for measurement only: below)
 *   SP_FEAT_METER   0  count hint landing outcomes per operation type (eval/ needs it)
 *   SP_FEAT_NOISE   0  random short pauses in the version lock, to widen race windows (test/linearizability)
 *   SP_FEAT_HUGEPAGE  1  ask for transparent huge pages for the node arena (madvise; chunks are 2 MB)
 *   SP_NODE_SIZE 2048  bytes per node
 *   SP_ARENA_BITS  25  nodes are named by SP_ARENA_BITS-bit indices; the arena hands out at most 2^bits
 *   SP_MAX_THREADS 1024 threads that may use the index at the same time (EBR slots: 64 bytes each,
 *                  and the epoch scan reads only as many as were ever claimed)
 *   SP_EBR_SCAN     64 retires between attempts to advance the epoch and reclaim
 */
#ifndef SP_CONFIG_H
#define SP_CONFIG_H

/* ---- switches ---- */

#ifndef SP_CHECKS
#  ifdef NDEBUG
#    define SP_CHECKS 0
#  else
#    define SP_CHECKS 1
#  endif
#endif

/*
 * Huge pages for the node arena (mem/arena.c). A lookup touches a leaf, a hint table and (in a database) a
 * record, all far apart: with 4 KB pages most of them also miss the TLB. The arena's chunks are 2 MB,
 * aligned to their size, and are madvise(MADV_HUGEPAGE)d, which is enough when the kernel's
 * transparent_hugepage setting is "madvise" or "always". Only a hint to the kernel: nothing depends on it.
 */
#ifndef SP_FEAT_HUGEPAGE
#define SP_FEAT_HUGEPAGE 1
#endif

/*
 * Hint model: an advisory map key -> candidate leaf (hint.h). The tree never
 * trusts it; any model, including a wrong one, leaves results unchanged.
 *   SP_HINT_NOP    no candidates: every operation descends from the root
 *   SP_HINT_CHAOS  hostile test model: stale, dead, foreign and random nodes
 *   SP_HINT_ZLOC   a hierarchy of fitted tables, kept up locally and by relays (hint/models/zloc/)
 * Select with e.g. -DSP_HINT=SP_HINT_CHAOS.
 */
#define SP_HINT_NOP   1
#define SP_HINT_CHAOS 2
#define SP_HINT_ZLOC  3
#ifndef SP_HINT
#define SP_HINT SP_HINT_ZLOC
#endif

/* ---- parameters ---- */

/*
 * Count, per operation type, how each hint landing turned out (outcome classes
 * and hop counts) in sp_t.meter. For the evaluation harness (eval/); off = zero cost.
 */
#ifndef SP_FEAT_METER
#define SP_FEAT_METER 0
#endif

/*
 * Schedule noise for the concurrency tests (lock.h, vl_noise): now and then a pause of random length at
 * every version-lock step, between a reader's loads and its validation and inside every writer's
 * critical section. A race needs two threads in the same few nanoseconds; the pauses stretch those
 * windows so that random scheduling meets them. Off = zero cost.
 */
#ifndef SP_FEAT_NOISE
#define SP_FEAT_NOISE 0
#endif

#ifndef SP_ZLOC_T
#define SP_ZLOC_T 4              /* zloc: a bucket holding this many leaf starts becomes a table of its own */
#endif
#ifndef SP_ZLOC_BPL
#define SP_ZLOC_BPL 2            /* zloc: buckets per leaf start, in every table */
#endif
#ifndef SP_ZLOC_MAXDEPTH
#define SP_ZLOC_MAXDEPTH 8       /* zloc: levels of tables below the top one */
#endif
#ifndef SP_ZLOC_MIN_LEAVES
#define SP_ZLOC_MIN_LEAVES 64    /* zloc: no hierarchy below this many leaves (small: local repairs keep it cheap) */
#endif
#ifndef SP_ZLOC_DEEPEN_CAP
#define SP_ZLOC_DEEPEN_CAP 1024  /* zloc: most leaves one deepen / refit walk covers */
#endif
#ifndef SP_ZLOC_RELAY_STEP
#define SP_ZLOC_RELAY_STEP 256   /* zloc: entries one sampled operation fills of a table being replaced */
#endif
#ifndef SP_ZLOC_RELAY_EVERY
#define SP_ZLOC_RELAY_EVERY 8    /* zloc: while a relay runs, one landing that hit in this many (per thread) takes a step */
#endif
#ifndef SP_ZLOC_LENS_ROOM
#define SP_ZLOC_LENS_ROOM 4      /* zloc: bytes of the keys' common prefix kept in its projections (zloc/tab.h "Lens") */
#endif
#ifndef SP_ZLOC_SET_CAP
#define SP_ZLOC_SET_CAP 64       /* zloc: entries one split / unlink may rewrite while holding locks */
#endif

/*
 * zloc's mechanisms, each of which can be turned off to measure what it earns (make ablation,
 * eval/ablation.py; the last results are in eval/out/ablation.tsv). For measurement only: every one of them pays in some
 * workload, so use the default, all on. SP_ZLOC_OFF is the set of mechanisms turned off, e.g.
 * -DSP_ZLOC_OFF=SP_ZLOC_MECH_REPAIR; code asks ZLOC_ON(REPAIR).
 *
 *   REPAIR     a bad landing rewrites the entry that served it
 *   DEEPEN     a crowded leaf-pair bucket becomes a table of its own
 *   REFIT      a sub-table that keys have outgrown is fitted again
 *   COPY       keys above the top table grow it by a copy relay (off: a whole-tree fit)
 *   EVENTS     splits and unlinks rewrite the entries they move (under the tree's locks)
 *   LENS       projections skip the keys' common prefix
 *   NEXT       an entry names a second leaf, the one that starts inside its bucket
 *   CROWDED    deepen first checks cheaply that the bucket is crowded
 *   RELAY      big fits and copies are spread over many operations (off: done in one go)
 *   SUBTABLES  the hierarchy (off: one flat top table)
 *   REGROW     the whole tree is fitted again each time it doubles
 *   SEGMENT    a crowded bucket whose leaves the projection cannot tell apart becomes a segment (by key bytes)
 */
#define SP_ZLOC_MECH_REPAIR    0x001
#define SP_ZLOC_MECH_DEEPEN    0x002
#define SP_ZLOC_MECH_REFIT     0x004
#define SP_ZLOC_MECH_COPY      0x008
#define SP_ZLOC_MECH_EVENTS    0x010
#define SP_ZLOC_MECH_LENS      0x020
#define SP_ZLOC_MECH_NEXT      0x040
#define SP_ZLOC_MECH_CROWDED   0x080
#define SP_ZLOC_MECH_RELAY     0x100
#define SP_ZLOC_MECH_SUBTABLES 0x200
#define SP_ZLOC_MECH_REGROW    0x400
#define SP_ZLOC_MECH_SEGMENT   0x800
#define SP_ZLOC_MECH_ALL       0xFFF
#ifndef SP_ZLOC_OFF
#define SP_ZLOC_OFF 0
#endif
#define ZLOC_ON(mech) (!(SP_ZLOC_OFF & SP_ZLOC_MECH_##mech))

#ifndef SP_HINT_MAX_HOPS
#define SP_HINT_MAX_HOPS 3
#endif

#ifndef SP_NODE_SIZE
#define SP_NODE_SIZE 2048
#endif

#ifndef SP_ARENA_BITS
#define SP_ARENA_BITS 25
#endif

#ifndef SP_MAX_THREADS
#define SP_MAX_THREADS 1024
#endif

#ifndef SP_EBR_SCAN
#define SP_EBR_SCAN 64
#endif

#define SP_CACHE_LINE 64

/* ---- consistency ---- */

#if defined(__cplusplus) && !defined(_Static_assert)
#define _Static_assert static_assert                     /* the public header reaches here from C++ too */
#endif

_Static_assert((SP_NODE_SIZE & (SP_NODE_SIZE - 1)) == 0 && SP_NODE_SIZE >= 512,
               "SP_NODE_SIZE must be a power of two >= 512");
_Static_assert(SP_ARENA_BITS >= 8 && SP_ARENA_BITS <= 32, "SP_ARENA_BITS out of range");
_Static_assert(SP_MAX_THREADS >= 1 && SP_MAX_THREADS <= 4096, "SP_MAX_THREADS out of range");
_Static_assert(SP_HINT >= SP_HINT_NOP && SP_HINT <= SP_HINT_ZLOC, "SP_HINT out of range");
_Static_assert(SP_ZLOC_T >= 2 && SP_ZLOC_T <= 64 && SP_ZLOC_BPL >= 1 && SP_ZLOC_BPL <= 16 &&
               SP_ZLOC_MAXDEPTH >= 1 && SP_ZLOC_MAXDEPTH <= 16, "SP_ZLOC_* out of range");
_Static_assert((SP_ZLOC_OFF & ~SP_ZLOC_MECH_ALL) == 0, "SP_ZLOC_OFF: unknown mechanism");
_Static_assert(SP_HINT_MAX_HOPS >= 0 && SP_HINT_MAX_HOPS <= 32, "SP_HINT_MAX_HOPS out of range");
_Static_assert(SP_EBR_SCAN >= 1, "SP_EBR_SCAN must be >= 1");

#endif
