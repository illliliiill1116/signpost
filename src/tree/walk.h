/*
 * walk.h -- how an operation finds its leaf: the optimistic descent from the
 * root, and landing on a leaf proposed by the hint model. Static inline so each
 * operation compiles its own copy; private to src/tree/.
 */
#ifndef SP_TREE_WALK_H
#define SP_TREE_WALK_H

#include "tree/tree.h"

/*
 * Optimistic top-down descent. On return nd[l] / nv[l] = the node covering
 * `key` at level l and the (unlocked) version it had when we read it; the
 * height that was used is returned. Only what is needed to follow pointers
 * safely is validated here: the caller validates whatever it acts on.
 *
 * Hand-over-hand: a parent is validated before a child pointer read from it is
 * used, and once more after the child's version is read, so the child pointer
 * is known to have been current at the moment the child's version was taken.
 * Walking right on a level needs the same check for `next`.
 */
static inline unsigned descend(sp_t *t, sp_key_t key, node_t **nd, uint64_t *nv)
{
    unsigned h, top, l;
    node_t  *n;
    uint64_t v;
restart:
    SP_CPU_RELAX();
    h   = SP_RD_ACQ(t->height);
    top = h - 1;
    l   = top;
    n   = t->head[top];
    v   = vl_load(&n->ctrl);
    for (;;) {
        for (;;) {                                   /* while key is to the right of this node */
            int right = node_fence_le_opt(n, v, &n->hi, key);
            if (right < 0) goto restart;
            if (!right) break;
            node_t *next = SP_RD_ACQ(n->next);
            if (!next) goto restart;
            uint64_t next_v = vl_load(&next->ctrl);
            if ((v & VL_WRITER) || !vl_valid(&n->ctrl, v)) goto restart;
            n = next;
            v = next_v;
        }
        if (v & VL_WRITER) {
            /* being written. If the parent is unchanged, just re-read this child from it. */
            if (l < top) {
                SP_CPU_RELAX();
                if (vl_valid(&nd[l + 1]->ctrl, nv[l + 1])) {
                    l++;
                    n = nd[l];
                    v = nv[l];
                    goto down;
                }
            }
            goto restart;
        }
        nd[l] = n;
        nv[l] = v;
down:
        if (l == 0) return h;
        uint32_t i = node_route_opt(n, v, key);
        if (i == SP_RESTART) goto restart;
        slot_t *cs = &node_kids(n)[i];
        SP_TOUCH(cs, sizeof *cs);
        node_t *child = SP_RD(cs->kid);
        if (!child || !vl_valid(&n->ctrl, v)) goto restart;
        uint64_t child_v = vl_load(&child->ctrl);
        if (!vl_valid(&n->ctrl, v)) goto restart;
        n = child;
        v = child_v;
        l--;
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
 * candidate: descend from the root. `o` is filled in for hint_feedback either way.
 *
 * o->hops counts the steps right on all levels together (at most SP_HINT_MAX_HOPS);
 * o->level is the candidate's level, i.e. the steps down after the landing.
 *
 * land_from does the checking for a given candidate n (tests call it directly).
 */
static inline node_t *land_from(sp_t *t, sp_key_t key, node_t *n, uint64_t *vout, hint_obs_t *o);

static inline node_t *land(sp_t *t, sp_key_t key, uint64_t *vout, hint_obs_t *o)
{
    o->cand    = NULL;
    o->leaf    = NULL;
    o->above   = NULL;
    o->hops    = 0;
    o->level   = 0;
    o->outcome = SP_OBS_NONE;
    o->loads   = 0;
#if SP_FEAT_METER
    hint_loads_tl = 0;
#endif
    node_t *n = hint_land(&t->hint, key);
#if SP_FEAT_METER
    o->loads = hint_loads_tl > 255 ? 255 : (uint8_t)hint_loads_tl;
#endif
    return land_from(t, key, n, vout, o);
}

static inline node_t *land_from(sp_t *t, sp_key_t key, node_t *n, uint64_t *vout, hint_obs_t *o)
{
    o->above = NULL;
    if (!n) return NULL;
    o->cand    = n;
    o->outcome = SP_OBS_REJECTED;
    uint64_t v = vl_load(&n->ctrl);
    unsigned l = SP_RD(n->level);                      /* the level the walk is on; checked below like everything else */
    if (l >= SP_MAX_HEIGHT) return NULL;               /* also SP_LEVEL_DEAD */
    o->level = (uint8_t)l;
    for (unsigned hops = 0;;) {
        if ((v & VL_WRITER) || SP_RD(n->level) != l || SP_RD(n->owner) != t->id ||
            node_fence_le_opt(n, v, &n->lo, key) != 1)                 /* above key, or unreadable */
            return NULL;
        int right = node_fence_le_opt(n, v, &n->hi, key);
        if (right < 0) return NULL;
        if (!right) {
            if (l == 0) {
                o->hops    = (uint8_t)hops;
                o->outcome = hops ? SP_OBS_WALKED : SP_OBS_HIT;
                *vout      = v;
                return n;
            }
            uint32_t i = node_route_opt(n, v, key);
            if (i == SP_RESTART) return NULL;
            slot_t *cs = &node_kids(n)[i];
            SP_TOUCH(cs, sizeof *cs);
            node_t *child = SP_RD(cs->kid);
            if (!child || !vl_valid(&n->ctrl, v)) return NULL;
            uint64_t child_v = vl_load(&child->ctrl);
            if (!vl_valid(&n->ctrl, v)) return NULL;  /* child was n's child for key when its version was taken */
            if (l == 1) o->above = n;
            n = child;
            v = child_v;
            l--;
            continue;
        }
        if (hops == SP_HINT_MAX_HOPS) {
            o->outcome = SP_OBS_FALLBACK;
            return NULL;
        }
        node_t *next = SP_RD_ACQ(n->next);
        if (!next) return NULL;
        uint64_t next_v = vl_load(&next->ctrl);
        if (!vl_valid(&n->ctrl, v)) return NULL;       /* n->hi / n->next were torn */
        n = next;
        v = next_v;
        hops++;
    }
}

/* position of key among the num entries of a leaf read optimistically under v (*found: whether it is there), or SP_RESTART */
static inline uint32_t leaf_find_kf_opt(const sp_kfn_t *kf, node_t *leaf, uint64_t v, uint32_t num, sp_key_t key, int *found)
{
#if SP_FEAT_LEAF_TAGS
    uint32_t pos = node_leaf_find_opt(leaf, v, num, key, kf);
    *found = pos < num;
#else
    uint32_t pos = node_leaf_lower_bound_opt(leaf, v, num, key, kf);
    *found = 0;
    if (pos < num) {
        if (node_hd(leaf, SP_LW(kf), pos) == node_hkey(key, kf ? SP_RD(leaf->pfx) : 0, SP_LW(kf))) {
            int r = node_leaf_tie_opt(leaf, v, pos, key, kf);
            if (r < 0) return SP_RESTART;
            *found = r;
        }
    }
#endif
    return pos;
}

static inline uint32_t leaf_find_opt(sp_t *t, node_t *leaf, uint64_t v, uint32_t num, sp_key_t key, int *found)
{
    return leaf_find_kf_opt(t->kf, leaf, v, num, key, found);
}

/* the landing was not used after all (the leaf changed under us) */
/*
 * The common case of land, for the fast paths: the model's candidate is itself an unlocked leaf of t
 * covering key, exactly what land_from accepts with no step (a locked candidate is waited for once:
 * on a hot leaf, YCSB A at 16 threads +7%). Returns it (version in *vout) or NULL;
 * NULL says nothing about why, and the caller does the whole operation again through land.
 * Writes nothing to memory: an observation of this case is all constants (land_leaf_done).
 */
static inline node_t *land_leaf(sp_t *t, sp_key_t key, uint64_t *vout)
{
    node_t *n = hint_land(&t->hint, key);
    if (!n) return NULL;
    uint64_t v = vl_load(&n->ctrl);
    if (v & VL_WRITER) {            /* most locks are a quiet update or an insert: waiting once beats a descent */
        vl_wait(&n->ctrl);
        v = vl_load(&n->ctrl);
    }
    if ((v & VL_WRITER) || SP_RD(n->level) != 0 || SP_RD(n->owner) != t->id ||
        node_fence_le_opt(n, v, &n->lo, key) != 1 || node_fence_le_opt(n, v, &n->hi, key) != 0)
        return NULL;
    *vout = v;
    return n;
}

/* the operation finished on leaf n, landed by land_leaf: the observation land_from and land_done would make */
static inline void land_leaf_done(sp_t *t, sp_key_t key, node_t *n)
{
    hint_obs_t o = {.cand = n, .leaf = n, .above = NULL, .hops = 0, .level = 0, .outcome = SP_OBS_HIT};
    hint_feedback(&t->hint, t, key, &o);
}

static inline void land_failed(hint_obs_t *o) { o->outcome = SP_OBS_REJECTED; }

/* the operation finished on `leaf`, a validated leaf covering key (NULL: it finished some other way, e.g. by a split) */
static inline void land_done(sp_t *t, int op, sp_key_t key, hint_obs_t *o, node_t *leaf)
{
#if SP_FEAT_METER
    __atomic_fetch_add(&t->meter.outcome[op][o->outcome], 1, __ATOMIC_RELAXED);
    if (o->outcome == SP_OBS_WALKED) __atomic_fetch_add(&t->meter.hops[op][o->hops], 1, __ATOMIC_RELAXED);
    if ((o->outcome == SP_OBS_HIT || o->outcome == SP_OBS_WALKED) && o->level) {
        __atomic_fetch_add(&t->meter.levels[op], o->level, __ATOMIC_RELAXED);
        __atomic_fetch_add(&t->meter.up[op], 1, __ATOMIC_RELAXED);
        if (o->hops == 0) __atomic_fetch_add(&t->meter.up_hit[op], 1, __ATOMIC_RELAXED);
        if (o->hops <= 1) __atomic_fetch_add(&t->meter.up_near[op], 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&t->meter.loads[op], o->loads, __ATOMIC_RELAXED);
#else
    (void)op;
#endif
    o->leaf = leaf;
    hint_feedback(&t->hint, t, key, o);
}

#endif
