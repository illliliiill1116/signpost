/* snapshot.c -- best-effort views of nodes for hint models (see hint.h, hint/types.h) */
#include "tree/tree.h"
#include "tree/walk.h"

#define SNAP_TRIES 8

/* what a leaf's first and last keys are made from (num entries), read before validating; leaf_ends_keys after */
typedef struct {
    uint64_t first_head, last_head, first_val, last_val;
} leaf_ends_t;

static inline leaf_ends_t leaf_ends_rd(sp_t *t, node_t *n, uint32_t num)
{
    leaf_ends_t e = {0, 0, 0, 0};
    if (!num) return e;
    if (!t->kf) {                                   /* 8-byte keys: the heads are the keys (else the records are) */
        e.first_head = SP_RD(node_heads(n)[0]);
        e.last_head  = SP_RD(node_heads(n)[num - 1]);
    }
    e.first_val = SP_RD_ACQ(node_vals(n, t->kf)[0].val);
    e.last_val  = SP_RD_ACQ(node_vals(n, t->kf)[num - 1].val);
    return e;
}

/* validated: the records may be read */
static inline void leaf_ends_keys(sp_t *t, const leaf_ends_t *e, sp_key_t *first, sp_key_t *last)
{
    *first = node_leaf_key(t->kf, e->first_head, e->first_val);
    *last  = node_leaf_key(t->kf, e->last_head, e->last_val);
}

/* sp_node_read, and with `ends` sp_node_ends: a leaf's first and last keys too */
static int node_read(sp_t *t, node_t *n, hint_node_t *out, int ends)
{
    if (!n) return 0;
    for (int attempt = 0; attempt < SNAP_TRIES; attempt++) {
        uint64_t v = vl_load(&n->ctrl);
        if (v & VL_WRITER) return 0;
        sp_key_t lo    = sp_key_rd(n->lo);
        sp_key_t hi    = sp_key_rd(n->hi);
        node_t  *next  = SP_RD_ACQ(n->next);
        unsigned level = SP_RD(n->level);
        unsigned owner = SP_RD(n->owner);
        unsigned num   = level == 0 ? node_clamp_num(SP_RD(n->num), t->kf) : node_clamp_inum(SP_RD(n->num));
        unsigned sorted = SP_RD(n->sorted);
        leaf_ends_t leaf_ends = leaf_ends_rd(t, n, ends && level == 0 ? num : 0);
        if (!vl_valid(&n->ctrl, v)) continue;
        if (owner != t->id || level >= SP_MAX_HEIGHT) return 0;   /* also SP_LEVEL_DEAD */
        sp_key_t first = SP_KEY_MIN, last = SP_KEY_MIN;
        if (ends && num && level == 0) {
            if (sorted != num) {                /* a tail (node.h): its ends are its first and last entries once it is settled */
                if (!vl_upgrade(&n->ctrl, v)) return 0;
                node_leaf_quiesce(n);
                node_leaf_settle(n, t->kf);
                vl_unlock(&n->ctrl);
                continue;
            }
            leaf_ends_keys(t, &leaf_ends, &first, &last);
        }
        *out = (hint_node_t){.lo = lo, .hi = hi, .next = next, .level = level, .num = num, .first = first, .last = last};
        return 1;
    }
    return 0;
}

int sp_node_read(sp_t *t, node_t *n, hint_node_t *out) { return node_read(t, n, out, 0); }
int sp_node_ends(sp_t *t, node_t *n, hint_node_t *out) { return node_read(t, n, out, 1); }

size_t sp_node_kids(sp_t *t, node_t *n, hint_fence_t *out, size_t cap, hint_node_t *self)
{
    if (!n) return 0;
    for (int attempt = 0; attempt < SNAP_TRIES; attempt++) {
        uint64_t v = vl_load(&n->ctrl);
        if (v & VL_WRITER) return 0;
        sp_key_t lo    = sp_key_rd(n->lo);
        sp_key_t hi    = sp_key_rd(n->hi);
        node_t  *next  = SP_RD_ACQ(n->next);
        unsigned level = SP_RD(n->level);
        unsigned owner = SP_RD(n->owner);
        unsigned num   = node_clamp_inum(SP_RD(n->num));
        if (owner != t->id || level == 0 || level >= SP_MAX_HEIGHT) {
            if (!vl_valid(&n->ctrl, v)) continue;
            return 0;
        }
        size_t k = num < cap ? num : cap;
        for (size_t i = 0; i < k; i++) {
            out[i].lo   = sp_key_rd(node_ikeys(n)[i]);
            out[i].leaf = SP_RD(node_kids(n)[i].kid);
        }
        if (!vl_valid(&n->ctrl, v)) continue;
        if (self) *self = (hint_node_t){.lo = lo, .hi = hi, .next = next, .level = level, .num = num};
        return k;
    }
    return 0;
}

node_t *sp_node_cover(sp_t *t, sp_key_t key, unsigned level)
{
    node_t  *path[SP_MAX_HEIGHT];
    uint64_t versions[SP_MAX_HEIGHT];
    unsigned h = descend(t, key, path, versions);
    return level < h ? path[level] : NULL;
}
