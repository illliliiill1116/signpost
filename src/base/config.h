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
 *   SP_FEAT_ATOMIC_COPY 1  shift node entries with relaxed atomic word stores (race-free
 *                          against lock-free readers, what tsan needs) instead of memmove
 *   SP_RECLAIM      SP_RECLAIM_EBR  what happens to an unlinked node (see below): EBR, IMMEDIATE or PARK
 *   SP_HINT         SP_HINT_ZLOC which hint model sits in front of the tree (hint.h)
 *   SP_HINT_MAX_HOPS 3  leaves a hint landing may walk right before giving up
 *   SP_DMAP_BPL      2  dmap model: buckets per leaf
 *   SP_ZOOM_T        4  zoom model: leaf starts in a bucket that make it a table of its own
 *   SP_ZOOM_BPL      2  zoom model: buckets per leaf start
 *   SP_ZOOM_MAXDEPTH 8  zoom model: table levels below the top
 *   SP_ZOOM_MIN_LEAVES 1024  zoom model: smallest tree that gets a hierarchy
 *   SP_ZOOM_DEEPEN_CAP 1024  zoom model: leaves one feedback-driven sub-table is built from
 *   SP_ZOOM_SET_CAP 64  zoom model: table entries a split or unlink rewrites under its locks
 *   SP_DMAP_MIN_LEAVES 1024  dmap model: smallest tree that gets a table
 *   SP_DMAP_SET_CAP 64  dmap model: table entries a split or unlink rewrites under its locks
 *   SP_ZLOC_*            zloc model: as SP_ZOOM_* (T, BPL, MAXDEPTH, DEEPEN_CAP, SET_CAP), MIN_LEAVES 64,
 *                        RELAY_STEP 256 entries per relay step, RELAY_EVERY 8 (one hit in 8 takes a step),
 *                        LENS_ROOM 4 bytes of the common key prefix kept in the projections
 *   SP_PFX_MIN_LEAVES 64  pfx model: smallest tree that gets tables
 *   SP_PFX_LPB      32  pfx model: leaves per coarse bucket the coarse array is sized for
 *   SP_PFX_LPS      32  pfx model: leaves per fine set (4 entries) the fine table is sized for
 *   SP_PFX_ADMIT     8  pfx model: one in this many costly landings offers a fine entry
 *   SP_PFX_CREDIT    8  pfx model: one in this many fine hits credits the entry's value
 *   SP_FEAT_METER   0  count hint landing outcomes per operation type (eval/ needs it)
 *   SP_FEAT_LEAF_TAGS 1  a 1-byte fingerprint per entry: point lookups compare fingerprints, not a binary search
 *   SP_FEAT_TAG_ROOM  0  set aside the fingerprint bytes without using them (ablation: the capacity of LEAF_TAGS)
 *   SP_FEAT_HUGEPAGE  1  ask for transparent huge pages for the node arena (madvise; chunks are 2 MB)
 *   SP_FEAT_QUIET_UPDATE 1  an update of a value in place leaves the leaf's version as it was
 *   SP_FEAT_UNLINK  1  a delete that empties a leaf also unlinks the leaf from the tree
 *                      (0: delete is purely logical; empty leaves stay in place)
 *   SP_NODE_SIZE 2048  bytes per node
 *   SP_LEAF_HEAD_BYTES 4  head width in the leaves of a tree with key_of: 8, 4 or 2 (docs/leaf.md P3;
 *                         trees of 8-byte keys keep 8)
 *   SP_ARENA_BITS  25  nodes are named by SP_ARENA_BITS-bit indices; the arena hands out at most 2^bits
 *   SP_MAX_THREADS 128 threads that may use the index at the same time (EBR slots)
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
 * Inserting into a node shifts its arrays while lock-free readers may be
 * loading them. Shifting with memmove is a data race by the letter of C11
 * (harmless on every mainstream CPU for aligned words, because readers
 * validate and discard); shifting with relaxed atomic stores is race-free but
 * cannot use vector moves. Default to correct; measure before turning it off.
 */
#ifndef SP_FEAT_ATOMIC_COPY
#define SP_FEAT_ATOMIC_COPY 1
#endif
#if !SP_FEAT_ATOMIC_COPY && defined(__SANITIZE_THREAD__)
#  error "SP_FEAT_ATOMIC_COPY=0 is a known (benign) race; it cannot run under tsan"
#endif

/*
 * Unlinking an emptied leaf (and its separator in the parent) keeps scans and
 * memory proportional to the live data. It costs three locks instead of one on
 * the delete that empties a leaf; the tree is correct either way.
 */
#ifndef SP_FEAT_UNLINK
#define SP_FEAT_UNLINK 1
#endif

/*
 * Fingerprints (node.h, "Tags"). Every node keeps a 1-byte hash of each key beside its sorted keys,
 * and a point lookup or an update finds its key by comparing the fingerprints of the whole node, word
 * by word, instead of a binary search; an insert still binary-searches for its position. Keys stay
 * sorted, so scans, splits and the hint API see no difference. On by default: at 20M keys it made
 * point reads 16-29% faster (eval/out/ext-tags-20M.tsv) for about 20% slower loading. The bytes cost about 6% of the entries
 * per node: SP_FEAT_TAG_ROOM (with LEAF_TAGS=0) sets them aside without using them, so an ablation can separate the
 * search from the capacity.
 */
#ifndef SP_FEAT_LEAF_TAGS
#define SP_FEAT_LEAF_TAGS 1
#endif
#ifndef SP_FEAT_TAG_ROOM
#define SP_FEAT_TAG_ROOM 0
#endif
#define SP_TAG_ON (SP_FEAT_LEAF_TAGS || SP_FEAT_TAG_ROOM)   /* derived: the layout has the tag bytes */

/*
 * Huge pages for the node arena (mem.c). A lookup touches a leaf, a hint table and (in a database) a
 * record, all far apart: with 4 KB pages most of them also miss the TLB. The arena's chunks are 2 MB,
 * aligned to their size, and are madvise(MADV_HUGEPAGE)d, which is enough when the kernel's
 * transparent_hugepage setting is "madvise" or "always". Only a hint to the kernel: nothing depends on it.
 */
#ifndef SP_FEAT_HUGEPAGE
#define SP_FEAT_HUGEPAGE 1
#endif

/*
 * Quiet updates (put.c). An update of a key already in a leaf only stores one 8-byte value: no key,
 * position or count moves. It still takes the leaf's lock (an insert next to it shifts the slots), but
 * gives it back with the version it had (vl_abort), so optimistic readers of the leaf, which read the
 * value in one atomic load either before or after the store, are not sent back: under a skewed
 * update-heavy load every update of a hot leaf would otherwise restart all of its readers. Writers that
 * read the same version before still find what they read (Masstree updates values the same way).
 */
#ifndef SP_FEAT_QUIET_UPDATE
#define SP_FEAT_QUIET_UPDATE 1
#endif

/*
 * Reclamation of unlinked nodes. A reader may still hold a pointer to one.
 *
 *   SP_RECLAIM_EBR        epoch-based: freed once every operation that could have
 *                         seen the node is over (mem.h). Costs one seq_cst store
 *                         per operation; a thread stalled inside an operation
 *                         delays all reclamation.
 *   SP_RECLAIM_IMMEDIATE  freed at once. Safe because arena memory is type-stable
 *                         and versions never restart: a stale reader fails its
 *                         version validation. Free for readers, but EVERY value
 *                         taken from shared memory must be validated before use.
 *   SP_RECLAIM_PARK       kept aside until ebr_quiesce(): nothing is reused while
 *                         the index is in use. A baseline for the other two.
 *
 * Select with e.g. -DSP_RECLAIM=SP_RECLAIM_IMMEDIATE.
 */
#define SP_RECLAIM_EBR       1
#define SP_RECLAIM_IMMEDIATE 2
#define SP_RECLAIM_PARK      3
#ifndef SP_RECLAIM
#define SP_RECLAIM SP_RECLAIM_EBR
#endif
/* the epoch machinery (mem.h) is built when nodes use it, or when a hint model keeps raw memory readers may hold */
#define SP_HINT_NEEDS_EBR (SP_HINT == SP_HINT_DMAP || SP_HINT == SP_HINT_ZOOM || SP_HINT == SP_HINT_PFX || SP_HINT == SP_HINT_ZLOC)
#define SP_FEAT_EBR (SP_RECLAIM == SP_RECLAIM_EBR || SP_HINT_NEEDS_EBR)   /* derived */

/*
 * Hint model: an advisory map key -> candidate leaf (hint.h). The tree never
 * trusts it; any model, including a wrong one, leaves results unchanged.
 *   SP_HINT_NOP    no candidates: every operation descends from the root
 *   SP_HINT_CHAOS  hostile test model: stale, dead, foreign and random nodes
 *   SP_HINT_DMAP   direct-mapped table (hint/models/dmap/)
 *   SP_HINT_ZOOM   hierarchy of re-fitted tables (hint/models/zoom/)
 *   SP_HINT_PFX    data-driven prefix entries over a coarse array (hint/models/pfx/)
 *   SP_HINT_ZLOC   zoom with local maintenance and relays instead of rebuilds (hint/models/zloc/)
 * Select with e.g. -DSP_HINT=SP_HINT_CHAOS.
 */
#define SP_HINT_NOP   1
#define SP_HINT_CHAOS 2
#define SP_HINT_DMAP  3   /* direct-mapped table: bucket of the key space -> leaf */
#define SP_HINT_ZOOM  4   /* hierarchy of tables, each re-fitted to the leaves it holds */
#define SP_HINT_PFX   5   /* coarse array to nodes above the leaves + value-admitted prefix entries */
#define SP_HINT_ZLOC  6   /* zoom's tables, repaired region by region and relayed, never rebuilt */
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

#ifndef SP_DMAP_BPL
#define SP_DMAP_BPL 2            /* dmap: buckets per leaf the table is sized for */
#endif

#ifndef SP_ZOOM_T
#define SP_ZOOM_T 4              /* zoom: a bucket holding this many leaf starts becomes a table of its own */
#endif

#ifndef SP_ZOOM_BPL
#define SP_ZOOM_BPL 2            /* zoom: buckets per leaf start, in every table */
#endif

#ifndef SP_ZOOM_MAXDEPTH
#define SP_ZOOM_MAXDEPTH 8       /* zoom: levels of tables below the top one */
#endif

#ifndef SP_ZOOM_MIN_LEAVES
#define SP_ZOOM_MIN_LEAVES 1024  /* zoom: no hierarchy below this many leaves */
#endif

#ifndef SP_ZOOM_DEEPEN_CAP
#define SP_ZOOM_DEEPEN_CAP 1024  /* zoom: most leaves a feedback-built sub-table covers */
#endif

#ifndef SP_ZOOM_SET_CAP
#define SP_ZOOM_SET_CAP 64       /* zoom: entries one split / unlink may rewrite while holding locks */
#endif

#ifndef SP_DMAP_MIN_LEAVES
#define SP_DMAP_MIN_LEAVES 1024  /* dmap: no table below this many leaves */
#endif

#ifndef SP_DMAP_SET_CAP
#define SP_DMAP_SET_CAP 64       /* dmap: entries one split / unlink may rewrite while holding locks */
#endif

#ifndef SP_ZLOC_T
#define SP_ZLOC_T 4              /* zloc: as SP_ZOOM_T */
#endif
#ifndef SP_ZLOC_BPL
#define SP_ZLOC_BPL 2            /* zloc: as SP_ZOOM_BPL */
#endif
#ifndef SP_ZLOC_MAXDEPTH
#define SP_ZLOC_MAXDEPTH 8       /* zloc: as SP_ZOOM_MAXDEPTH */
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
#ifndef SP_LEAF_HEAD_BYTES
#define SP_LEAF_HEAD_BYTES 4     /* head width in the leaves of a tree with key_of: 8, 4 or 2 (docs/leaf.md P3) */
#endif
#ifndef SP_ZLOC_LENS_ROOM
#define SP_ZLOC_LENS_ROOM 4      /* zloc: bytes of the keys' common prefix kept in its projections (zloc.h "Lens") */
#endif
#ifndef SP_ZLOC_SET_CAP
#define SP_ZLOC_SET_CAP 64       /* zloc: entries one split / unlink may rewrite while holding locks */
#endif

#ifndef SP_PFX_MIN_LEAVES
#define SP_PFX_MIN_LEAVES 64     /* pfx: no tables below this many leaves */
#endif

#ifndef SP_PFX_LPB
#define SP_PFX_LPB 32            /* pfx: leaves per coarse bucket */
#endif

#ifndef SP_PFX_LPS
#define SP_PFX_LPS 32            /* pfx: leaves per fine set of 4 entries */
#endif

#ifndef SP_PFX_ADMIT
#define SP_PFX_ADMIT 8           /* pfx: one in this many costly landings offers a fine entry */
#endif

#ifndef SP_PFX_CREDIT
#define SP_PFX_CREDIT 8          /* pfx: one in this many fine hits credits the entry */
#endif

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
#define SP_MAX_THREADS 128
#endif

#ifndef SP_EBR_SCAN
#define SP_EBR_SCAN 64
#endif

#define SP_CACHE_LINE 64

/* ---- consistency ---- */

#if defined(__cplusplus) && !defined(_Static_assert)
#define _Static_assert static_assert                     /* the public header reaches here from C++ too */
#endif

_Static_assert((SP_NODE_SIZE & (SP_NODE_SIZE - 1)) == 0 && SP_NODE_SIZE >= 256,
               "SP_NODE_SIZE must be a power of two >= 256");
_Static_assert(SP_ARENA_BITS >= 8 && SP_ARENA_BITS <= 32, "SP_ARENA_BITS out of range");
_Static_assert(SP_MAX_THREADS >= 1 && SP_MAX_THREADS <= 4096, "SP_MAX_THREADS out of range");
_Static_assert(SP_RECLAIM >= SP_RECLAIM_EBR && SP_RECLAIM <= SP_RECLAIM_PARK, "SP_RECLAIM out of range");
_Static_assert(SP_DMAP_BPL >= 1 && SP_DMAP_BPL <= 64, "SP_DMAP_BPL out of range");
_Static_assert(SP_ZOOM_T >= 2 && SP_ZOOM_T <= 64, "SP_ZOOM_T out of range");
_Static_assert(SP_ZOOM_BPL >= 1 && SP_ZOOM_BPL <= 16, "SP_ZOOM_BPL out of range");
_Static_assert(SP_ZOOM_MAXDEPTH >= 1 && SP_ZOOM_MAXDEPTH <= 16, "SP_ZOOM_MAXDEPTH out of range");
_Static_assert(SP_HINT >= SP_HINT_NOP && SP_HINT <= SP_HINT_ZLOC, "SP_HINT out of range");
_Static_assert(SP_ZLOC_T >= 2 && SP_ZLOC_T <= 64 && SP_ZLOC_BPL >= 1 && SP_ZLOC_BPL <= 16 &&
               SP_ZLOC_MAXDEPTH >= 1 && SP_ZLOC_MAXDEPTH <= 16, "SP_ZLOC_* out of range");
_Static_assert(SP_PFX_LPB >= 1 && SP_PFX_LPS >= 1 && SP_PFX_ADMIT >= 1 && SP_PFX_CREDIT >= 1, "SP_PFX_* out of range");
_Static_assert(SP_HINT_MAX_HOPS >= 0 && SP_HINT_MAX_HOPS <= 32, "SP_HINT_MAX_HOPS out of range");
_Static_assert(SP_EBR_SCAN >= 1, "SP_EBR_SCAN must be >= 1");

#endif
