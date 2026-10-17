/* snapshot.c -- best-effort views of the tree for hint models (see hint.h, hint/types.h) */
#include "tree/tree.h"
#include "tree/walk.h"

#define SNAP_TRIES 8

int sp_node_read(sp_t *t, node_t *n, hint_node_t *out)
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
        uint64_t first_head = 0, last_head = 0, first_val = 0, last_val = 0;
        if (num && level == 0 && !t->kf) {          /* 8-byte keys: the heads are the keys (else the records are) */
            SP_TOUCH(&node_heads(n)[0], 8);
            SP_TOUCH_PAR(&node_heads(n)[num - 1], 8);
            first_head = SP_RD(node_heads(n)[0]);
            last_head = SP_RD(node_heads(n)[num - 1]);
        }
        if (num && level == 0) {
            first_val = SP_RD_ACQ(node_vals(n, t->kf)[0].val);
            last_val = SP_RD_ACQ(node_vals(n, t->kf)[num - 1].val);
        }
        if (!vl_valid(&n->ctrl, v)) continue;
        if (owner != t->id || level >= SP_MAX_HEIGHT) return 0;   /* also SP_LEVEL_DEAD */
        sp_key_t first = SP_KEY_MIN, last = SP_KEY_MIN;
        if (num && level == 0) {                                    /* validated: the records may be read */
            first = node_leaf_key(t->kf, first_head, first_val);
            last  = node_leaf_key(t->kf, last_head, last_val);
        }
        *out = (hint_node_t){.lo = lo, .hi = hi, .next = next, .level = level, .num = num, .first = first, .last = last};
        return 1;
    }
    return 0;
}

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
        SP_TOUCH(node_iheads(n), k * sizeof(uint64_t));
        SP_TOUCH_PAR(node_ipls(n), k * sizeof(uint64_t));
        SP_TOUCH_PAR(node_kids(n), k * sizeof(slot_t));
        for (size_t i = 0; i < k; i++) {
            out[i].lo   = node_isep_rd(n, i);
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

void sp_leaf_snapshot(sp_t *t, hint_fence_t *out, size_t cap, hint_snap_t *snap)
{
    for (int attempt = 0; attempt < SNAP_TRIES; attempt++) {
        int ok = 1;
        snap->n = 0;
        snap->has_keys = 0;
        node_t *n = t->head[0];
        while (n && snap->n < cap) {
            uint64_t v = vl_load(&n->ctrl);
            if (v & VL_WRITER) {
                vl_wait(&n->ctrl);
                continue;
            }
            sp_key_t lo    = sp_key_rd(n->lo);
            uint32_t num   = node_clamp_num(SP_RD(n->num), t->kf);
            if (num && !t->kf) { SP_TOUCH(&node_heads(n)[0], 8); SP_TOUCH_PAR(&node_heads(n)[num - 1], 8); }
            uint64_t first_head = num && !t->kf ? SP_RD(node_heads(n)[0]) : 0, last_head = num && !t->kf ? SP_RD(node_heads(n)[num - 1]) : 0;
            uint64_t first_val = num ? SP_RD_ACQ(node_vals(n, t->kf)[0].val) : 0, last_val = num ? SP_RD_ACQ(node_vals(n, t->kf)[num - 1].val) : 0;
            unsigned level = SP_RD(n->level);
            node_t  *next  = SP_RD_ACQ(n->next);
            if (!vl_valid(&n->ctrl, v)) continue;                /* changed while reading: read it again */
            sp_key_t first = num && level == 0 ? node_leaf_key(t->kf, first_head, first_val) : SP_KEY_MIN;   /* validated: records readable */
            sp_key_t last  = num && level == 0 ? node_leaf_key(t->kf, last_head, last_val) : SP_KEY_MIN;

            if (level != 0 || (snap->n && !sp_key_lt(out[snap->n - 1].lo, lo))) {
                ok = 0;                                         /* walked onto a dead node, or out of order */
                break;
            }
            out[snap->n].lo   = lo;
            out[snap->n].leaf = n;
            snap->n++;
            if (num) {
                if (!snap->has_keys) {
                    snap->has_keys = 1;
                    snap->kmin = first;
                }
                snap->kmax = last;
            }
            n = next;
        }
        if (ok) return;
    }
    /* out of tries: what we have is in order and still a valid hint source */
}
