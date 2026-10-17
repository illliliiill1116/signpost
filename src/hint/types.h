/*
 * types.h -- the data that crosses the hint interface (see hint.h): what a
 * landing achieved, and the leaf list the tree hands to models.
 */
#ifndef SP_HINT_TYPES_H
#define SP_HINT_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include "node/node.h"
#include "base/touch.h"

struct sp;

/* what the landing achieved */
enum {
    SP_OBS_NONE,        /* the model had no candidate */
    SP_OBS_HIT,         /* reached the covering leaf with no step right (after obs.level steps down) */
    SP_OBS_WALKED,      /* reached the covering leaf after obs.hops steps to the right */
    SP_OBS_REJECTED,    /* candidate unusable: locked, not a live node of this tree, above the key, or
                           the leaf changed before it could be used */
    SP_OBS_FALLBACK,    /* more than SP_HINT_MAX_HOPS steps to the right: gave up */
};

/*
 * HINT_TOUCH(p) / HINT_TOUCH_PAR(p): the model's memory accesses, for the evaluation's cache model
 * (base/touch.h): one per table word a landing reads (header, entry, sub-table ...), and in the slow
 * paths for the entries it writes; HINT_TOUCH_RANGE for a whole new table. HINT_TOUCH is a dependent
 * access (its address came from the previous one), HINT_TOUCH_PAR one issued alongside the previous
 * access (two independent probes overlap their misses). Compile to nothing without SP_FEAT_METER.
 */
#define HINT_TOUCH(p)             SP_TOUCH((p), sizeof *(p))
#define HINT_TOUCH_PAR(p)         SP_TOUCH_PAR((p), sizeof *(p))
#define HINT_TOUCH_RANGE(p, len)  SP_TOUCH((p), (len))

/*
 * Dependent memory loads a model makes inside hint_land (table header, entry, sub-table ...), counted
 * when SP_FEAT_METER is on so the evaluation can charge the model for its own lookups (the older
 * `loads` / `visits` columns). Models call HINT_COUNT_LOAD() once per load that depends on the previous
 * one; it compiles to nothing otherwise.
 */
#if SP_FEAT_METER
extern __thread uint32_t hint_loads_tl;
#  define HINT_COUNT_LOAD() (hint_loads_tl++)
#else
#  define HINT_COUNT_LOAD() ((void)0)
#endif

typedef struct {
    node_t  *leaf;      /* the leaf that really covered the key, validated (NULL: the operation ended in a split or an unlink) */
    uint8_t  outcome;   /* SP_OBS_* */
    uint8_t  hops;      /* steps right, on every level together */
    uint8_t  level;     /* the candidate's level: steps down after landing (0 = it was a leaf) */
    uint8_t  loads;     /* model loads in this landing (SP_FEAT_METER builds only; saturates at 255) */
} hint_obs_t;

/*
 * Services the tree provides to models (src/tree/snapshot.c).
 *
 * sp_leaf_snapshot walks the leaf chain optimistically and lists the leaves
 * left to right: out[i].lo strictly increasing, out[0].lo == SP_KEY_MIN, at most
 * `cap` entries. It is BEST EFFORT: concurrent splits and unlinks may make it
 * stale or (after repeated conflicts) short, which a hint tolerates by the
 * valid-start lemma. It also reports the smallest and largest key it saw.
 * Call it from inside an operation (hint_feedback is) or when nothing runs.
 */
typedef struct {
    sp_key_t lo;
    node_t  *leaf;
} hint_fence_t;

typedef struct {
    size_t   n;          /* entries written to out */
    int      has_keys;   /* kmin/kmax valid: at least one key was seen */
    sp_key_t kmin, kmax;
} hint_snap_t;

/*
 * Structure events (hint.h), delivered while the tree holds the nodes' locks. Everything a model may
 * want to know is in the event as values: a model never reads a node itself (it has no business with
 * node layout), it only stores node pointers and hands them back.
 *
 * split: leaf `left` (starting at left_lo) gave its upper part to the new leaf `right`, which covers
 *        [right_lo, right_hi); `succ` (NULL at the end of the chain) is the leaf starting at right_hi.
 * unlink: leaf `dead`, which covered [dead_lo, dead_hi), is gone; `left` absorbed its range and
 *        `succ` (NULL at the end) is the leaf starting at dead_hi, now left's neighbour.
 * shift: leaf `leaf` gave the start of its range, [old_lo, new_lo), to its left neighbour `left`, and
 *        starts at new_lo now (the tree evens out two leaves instead of splitting one). A leaf giving
 *        entries to its right neighbour needs no event: the neighbour starts lower, which every
 *        stored pointer to either leaf still allows.
 */
typedef struct {
    node_t  *left, *right, *succ;
    sp_key_t left_lo, right_lo, right_hi;
} hint_split_t;

typedef struct {
    node_t  *dead, *left, *succ;
    sp_key_t dead_lo, dead_hi;
} hint_unlink_t;

typedef struct {
    node_t  *leaf, *left;
    sp_key_t old_lo, new_lo;
} hint_shift_t;

/* a node as sp_node_read saw it */
typedef struct {
    sp_key_t lo, hi;     /* the range it covers */
    node_t  *next;       /* its right neighbour on the same level, NULL at the end; starts at hi */
    unsigned level;      /* 0 = leaf */
    unsigned num;        /* entries it holds (a leaf: keys; 0 for an empty leaf the tree keeps) */
    sp_key_t first, last;/* a leaf with num > 0: its smallest and largest key */
} hint_node_t;

/* what a model can report about itself (hint_stats); fields it has no notion of stay 0 */
typedef struct {
    uint64_t bytes;      /* memory held by the model's tables */
    uint64_t rebuilds;
    uint64_t repairs;
} hint_stats_t;

void sp_leaf_snapshot(struct sp *t, hint_fence_t *out, size_t cap, hint_snap_t *snap);

/*
 * sp_node_cover: the node on `level` that covered key during a descent from the
 * root (NULL if the tree has no such level). Best effort like the snapshot:
 * by the time the model stores it, it may have split, which the valid-start
 * lemma tolerates. A full descent: for slow paths, not for hint_land.
 */
node_t *sp_node_cover(struct sp *t, sp_key_t key, unsigned level);

/*
 * sp_node_read: how a model looks at a node it holds a pointer to (a stored entry, obs.leaf, a `next`).
 * Returns 1 and fills `out` if n is a live node of this tree and could be read consistently (one
 * optimistic read, validated); 0 otherwise: NULL, another tree's node, a dead or recycled node, or
 * one being written right now. Best effort: by the time the model uses the answer the node may have
 * split or died, which the valid-start lemma tolerates. Not for hint_land (it reads the model's own
 * state only); call it from feedback or a rebuild.
 */
int sp_node_read(struct sp *t, node_t *n, hint_node_t *out);

/*
 * sp_node_kids: the children of a node above the leaves, as sp_node_read reads a node (one optimistic
 * read, validated): out[i] = {lo of child i, child i}, left to right, out[0].lo == the node's lo. Returns
 * how many (at most cap), 0 if n is not a live internal node of this tree or could not be read; `self`
 * gets the node itself. The children of a level-1 node are leaves: reading the level-1 chain lists the
 * leaves with one node read per SP_CAP or so leaves instead of one per leaf.
 */
size_t sp_node_kids(struct sp *t, node_t *n, hint_fence_t *out, size_t cap, hint_node_t *self);

#endif
