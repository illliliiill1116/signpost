/*
 * walk.h -- how an operation finds its leaf: the optimistic descent from the
 * root, and landing on a leaf proposed by the hint model. Static inline so each
 * operation compiles its own copy; private to src/tree/.
 *
 * Names used throughout src/tree/: n is a node and v the version it was read
 * under; path[l] / versions[l] are the node a descent passed on level l and its
 * version; height is the number of levels the descent used.
 */
#ifndef SP_TREE_WALK_H
#define SP_TREE_WALK_H

#include "tree/tree.h"

/*
 * The two steps of every walk, hand-over-hand: the pointer is validated against n's version v, and again
 * after the version of the node it leads to is read, so it was n's when that version was taken. NULL: n
 * changed (or has no such node).
 */

/* n's child for key (n internal), its version in *child_version */
static inline __attribute__((always_inline)) node_t *step_down(node_t *n, uint64_t v, sp_key_t key, uint64_t *child_version)
{
    uint32_t pos = node_route_opt(n, v, key);
    if (pos == SP_RESTART) return NULL;
    slot_t *slot = &node_kids(n)[pos];
    SP_TOUCH(slot, sizeof *slot);
    node_t *child = SP_RD(slot->kid);
    if (!child || !vl_valid(&n->ctrl, v)) return NULL;     /* the pointer was n's ... */
    *child_version = vl_load(&child->ctrl);
    if (!vl_valid(&n->ctrl, v)) return NULL;               /* ... and still was when child's version was taken */
    return child;
}

/* n's right neighbour, its version in *next_version (NULL also at the end of the level) */
static inline __attribute__((always_inline)) node_t *step_right(node_t *n, uint64_t v, uint64_t *next_version)
{
    node_t *next = SP_RD_ACQ(n->next);
    if (!next) return NULL;
    *next_version = vl_load(&next->ctrl);
    if (!vl_valid(&n->ctrl, v)) return NULL;               /* hi and next were n's when next was read */
    return next;
}

/*
 * Optimistic top-down descent. On return path[l] / versions[l] = the node covering
 * `key` at level l and the (unlocked) version it had when we read it; the
 * height that was used is returned. Only what is needed to follow pointers
 * safely is validated here: the caller validates whatever it acts on.
 *
 * Hand-over-hand: a parent is validated before a child pointer read from it is
 * used, and once more after the child's version is read, so the child pointer
 * is known to have been current at the moment the child's version was taken.
 * Walking right on a level needs the same check for `next`.
 *
 *     level 2      [ root ]                       1. read root's version v2
 *                     |  child = kids[route(key)]  2. read the pointer, check v2
 *                     v                            3. read child's version v1, check v2 again:
 *     level 1      [ P ] --next--> [ P' ]             the pointer was current when v1 was taken
 *                     |               ^ key >= P.hi: step right, the same three steps on `next`
 *                     v
 *     level 0      [ leaf ]                        a node being written (v locked): re-read it
 *                                                  from its parent if the parent is unchanged,
 *                                                  else start over from the root
 */
static inline unsigned descend(sp_t *t, sp_key_t key, node_t **path, uint64_t *versions)
{
    unsigned height, top, level;
    node_t  *n;
    uint64_t v;
restart:
    SP_CPU_RELAX();
    height = SP_RD_ACQ(t->height);
    top    = height - 1;
    level  = top;
    n      = t->head[top];
    v      = vl_load(&n->ctrl);
    for (;;) {
        for (;;) {                                   /* while key is to the right of this node */
            int right = node_fence_le_opt(n, v, &n->hi, key);
            if (right < 0) goto restart;
            if (!right) break;
            uint64_t next_version;
            node_t  *next = step_right(n, v, &next_version);
            if (!next) goto restart;
            n = next;
            v = next_version;
        }
        if (v & VL_WRITER) {
            /* being written. If the parent is unchanged, just re-read this child from it. */
            if (level < top) {
                SP_CPU_RELAX();
                if (vl_valid(&path[level + 1]->ctrl, versions[level + 1])) {
                    level++;
                    n = path[level];
                    v = versions[level];
                    goto down;
                }
            }
            goto restart;
        }
        path[level]     = n;
        versions[level] = v;
down:
        if (level == 0) return height;
        uint64_t child_version;
        node_t  *child = step_down(n, v, key, &child_version);
        if (!child) goto restart;
        n = child;
        v = child_version;
        level--;
    }
}

/*
 * Ask the hint model for a starting node and check it (see hint.h). The candidate
 * may be on any level: a node of level L with lo <= key is a valid start for
 * that level, so the landing walks right on L, then goes down hand-over-hand
 * (as descend does) to the leaf. Returns the leaf covering `key` together with
 * the version the checks were made under; the caller must validate that version
 * after reading the leaf, which also covers every check made on the leaf here
 * (in particular that it IS a leaf: level is checked on every node, against the
 * level the walk is on, under the version that is handed on). NULL = no usable
 * candidate: descend from the root. `obs` is filled in for hint_feedback either way.
 *
 *     candidate  [ C ] ---> [ C' ] ---> [ C'' ]     right while key >= hi (at most
 *                                          |         SP_HINT_MAX_HOPS steps, all levels together)
 *                                          v         then down, as descend does
 *                                       [ leaf ]
 *     rejected at once: locked, not a live node of this tree, or lo > key (the lemma's only condition)
 *
 * Only the candidate's lo is compared with the key: a node reached from it, down or right, starts at or
 * below the key by how it was reached (a route, or a step past a hi <= key), checked by the versions as
 * in descend. On keys that share long prefixes the fences tie on their heads, and each compare reads a
 * fence's bytes.
 *
 * obs->hops counts the steps right on all levels together (at most SP_HINT_MAX_HOPS);
 * obs->level is the candidate's level, i.e. the steps down after the landing.
 *
 * land_from does the checking for a given candidate n (tests call it directly).
 */
static inline node_t *land_from(sp_t *t, sp_key_t key, node_t *n, uint64_t *version_out, hint_obs_t *obs);

/* the model's candidate for key: asked once an operation, by its fast path (land_leaf) and, if that
   could not use it, by the general way (land_given) */
static inline node_t *land_ask(sp_t *t, sp_key_t key)
{
#if SP_FEAT_METER
    hint_loads_tl = 0;
#endif
    return hint_land(&t->hint, key);
}

/* a new observation of a landing: the model's loads in land_ask (the meter's only) */
static inline hint_obs_t obs_new(node_t *leaf, uint8_t outcome)
{
    hint_obs_t obs = {.leaf = leaf, .outcome = outcome};
#if SP_FEAT_METER
    obs.loads = hint_loads_tl > 255 ? 255 : (uint8_t)hint_loads_tl;
#endif
    return obs;
}

/* land with candidate n, which land_ask gave */
static inline node_t *land_given(sp_t *t, sp_key_t key, node_t *n, uint64_t *version_out, hint_obs_t *obs)
{
    *obs = obs_new(NULL, SP_OBS_NONE);
    return land_from(t, key, n, version_out, obs);
}

static inline node_t *land(sp_t *t, sp_key_t key, uint64_t *version_out, hint_obs_t *obs)
{
    return land_given(t, key, land_ask(t, key), version_out, obs);
}

static inline node_t *land_from(sp_t *t, sp_key_t key, node_t *n, uint64_t *version_out, hint_obs_t *obs)
{
    if (!n) return NULL;
    obs->outcome = SP_OBS_REJECTED;
    uint64_t v = vl_load(&n->ctrl);
    unsigned level = SP_RD(n->level);                  /* the level the walk is on; checked below like everything else */
    if (level >= SP_MAX_HEIGHT) return NULL;           /* also SP_LEVEL_DEAD */
    obs->level = (uint8_t)level;
    for (unsigned hops = 0, candidate = 1;; candidate = 0) {
        if ((v & VL_WRITER) || SP_RD(n->level) != level || SP_RD(n->owner) != t->id ||
            (candidate && node_fence_le_opt(n, v, &n->lo, key) != 1))  /* above key, or unreadable */
            return NULL;
        int right = node_fence_le_opt(n, v, &n->hi, key);
        if (right < 0) return NULL;
        if (!right) {                                  /* n covers key: down, or done at the leaf */
            if (level == 0) {
                obs->hops    = (uint8_t)hops;
                obs->outcome = hops ? SP_OBS_WALKED : SP_OBS_HIT;
                *version_out = v;
                return n;
            }
            uint64_t child_version;
            node_t  *child = step_down(n, v, key, &child_version);
            if (!child) return NULL;
            n = child;
            v = child_version;
            level--;
            continue;
        }
        if (hops == SP_HINT_MAX_HOPS) {
            obs->outcome = SP_OBS_FALLBACK;
            return NULL;
        }
        uint64_t next_version;
        node_t  *next = step_right(n, v, &next_version);
        if (!next) return NULL;
        n = next;
        v = next_version;
        hops++;
    }
}

/*
 * An operation on a leaf it holds an optimistic version of (leaf_get, leaf_put, leaf_del) returns its
 * result (0 or 1), or LEAF_RETRY: the leaf changed, or was locked, and the operation starts again from a
 * fresh landing or descent. The fast paths (get_fast, put_fast) return SLOW_PATH for anything but the
 * common case, and the whole operation is done again the general way.
 */
enum { LEAF_RETRY = -1, SLOW_PATH = -3 };

/*
 * The common case of land, for the fast paths: the model's candidate n (land_ask) is itself an unlocked
 * leaf of t covering key, exactly what land_from accepts with no step (a locked candidate is waited for once:
 * on a hot leaf, YCSB A at 16 threads +7%). Returns it (version in *version_out) or NULL;
 * NULL says nothing about why, and the caller does the whole operation again through land_given (with
 * the same candidate: a node above the leaves, which the model may name on purpose, is not asked twice).
 * Writes nothing to memory: an observation of this case is all constants (land_leaf_done).
 *
 * The heads of the fences decide lo < key < hi unless one equals the key's (keys that share long
 * prefixes: then the fences' bytes are read). `lazy` leaves that case to the caller: a get that finds
 * the key in the leaf needs no fences (a key the leaf holds is in its range), and one that does not
 * checks them then (land_leaf_covers). Not lazy: the fences are compared here (a put: it may insert).
 */
/* the fences of leaf n, read under v, hold key: lo <= key < hi, and v still valid (out of line: a tie of heads, or an absent key) */
static __attribute__((noinline)) int land_leaf_covers(node_t *n, uint64_t v, sp_key_t key)
{
    return node_fence_le_opt(n, v, &n->lo, key) == 1 && node_fence_le_opt(n, v, &n->hi, key) == 0 && vl_valid(&n->ctrl, v);
}

static inline node_t *land_leaf(sp_t *t, sp_key_t key, node_t *n, uint64_t *version_out, int lazy)
{
    if (!n) return NULL;
    uint64_t v = vl_load(&n->ctrl);
    if (v & VL_WRITER) {            /* most locks are a quiet update or an insert: waiting once beats a descent */
        vl_wait(&n->ctrl);
        v = vl_load(&n->ctrl);
    }
    if ((v & VL_WRITER) || SP_RD(n->level) != 0 || SP_RD(n->owner) != t->id)
        return NULL;
    uint64_t lo_head = __atomic_load_n(&n->lo.h, __ATOMIC_RELAXED), hi_head = __atomic_load_n(&n->hi.h, __ATOMIC_RELAXED);
    if (__builtin_expect(!(lo_head < key.h && key.h < hi_head), 0)) {   /* the heads decide: lo < key < hi */
        if (lazy ? !(lo_head <= key.h && key.h <= hi_head) : !land_leaf_covers(n, v, key)) return NULL;   /* lazy: a tie is the caller's */
    }
    *version_out = v;
    return n;
}


/* the landing was not used after all (the leaf changed under us) */
static inline void land_failed(hint_obs_t *obs) { obs->outcome = SP_OBS_REJECTED; }

/* the operation finished on `leaf`, a validated leaf covering key (NULL: it finished some other way, e.g. by a split) */
static inline void land_done(sp_t *t, int op, sp_key_t key, hint_obs_t *obs, node_t *leaf)
{
#if SP_FEAT_METER
    __atomic_fetch_add(&t->meter.outcome[op][obs->outcome], 1, __ATOMIC_RELAXED);
    if (obs->outcome == SP_OBS_WALKED) __atomic_fetch_add(&t->meter.hops[op][obs->hops], 1, __ATOMIC_RELAXED);
    if ((obs->outcome == SP_OBS_HIT || obs->outcome == SP_OBS_WALKED) && obs->level) {
        __atomic_fetch_add(&t->meter.levels[op], obs->level, __ATOMIC_RELAXED);
        __atomic_fetch_add(&t->meter.up[op], 1, __ATOMIC_RELAXED);
        if (obs->hops == 0) __atomic_fetch_add(&t->meter.up_hit[op], 1, __ATOMIC_RELAXED);
        if (obs->hops <= 1) __atomic_fetch_add(&t->meter.up_near[op], 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&t->meter.loads[op], obs->loads, __ATOMIC_RELAXED);
#else
    (void)op;
#endif
    obs->leaf = leaf;
    hint_feedback(&t->hint, t, key, obs);
}

/* the operation `op` finished on leaf n, landed by land_leaf: the observation land_from would have made (all constants) */
static inline void land_leaf_done(sp_t *t, int op, sp_key_t key, node_t *n)
{
    hint_obs_t obs = obs_new(n, SP_OBS_HIT);
    land_done(t, op, key, &obs, n);
}

#endif
