/* mutate.h -- changing a node: the caller holds its lock, or the node is private (part of node.h: include that) */
#ifndef SP_NODE_MUTATE_H
#define SP_NODE_MUTATE_H

static inline uint32_t node_cap(const node_t *n, const sp_kfn_t *kf) { return n->level == 0 ? node_leaf_cap(kf) : (uint32_t)SP_ICAP; }

/* open a hole at `pos` (num entries in use): leaf heads and values, or internal keys and children */
static inline void node_shift_right(node_t *n, unsigned w, uint32_t pos, uint32_t num)
{
    slot_t *v = node_slots_w(n, w);
    if (SP_SHIFT_BYTES && node_is_leaf(n)) {
        char *h = node_heads_w(n, w);
        if (pos < num) {                                    /* (an append moves nothing: no calls) */
            memmove(h + (pos + 1) * w, h + pos * w, (num - pos) * w);
            memmove(&v[pos + 1], &v[pos], (num - pos) * sizeof *v);
        }
    } else if (node_is_leaf(n)) {
        NODE_HEADS_AS(n, w, for (uint32_t i = num; i > pos; i--) {
            SP_WR(k[i], k[i - 1]);
            SP_WR_REL(v[i].val, v[i - 1].val);
        });
    } else {
        sp_key_t *k = node_ikeys(n);
        for (uint32_t i = num; i > pos; i--) {
            sp_key_wr(k[i], k[i - 1]);
            SP_WR_REL(v[i].val, v[i - 1].val);
        }
    }
}

/* close the hole at `pos` */
static inline void node_shift_left(node_t *n, unsigned w, uint32_t pos, uint32_t num)
{
    slot_t *v = node_slots_w(n, w);
    if (SP_SHIFT_BYTES && node_is_leaf(n)) {
        char *h = node_heads_w(n, w);
        if (pos + 1 < num) {
            memmove(h + pos * w, h + (pos + 1) * w, (num - pos - 1) * w);
            memmove(&v[pos], &v[pos + 1], (num - pos - 1) * sizeof *v);
        }
    } else if (node_is_leaf(n)) {
        NODE_HEADS_AS(n, w, for (uint32_t i = pos; i + 1 < num; i++) {
            SP_WR(k[i], k[i + 1]);
            SP_WR_REL(v[i].val, v[i + 1].val);
        });
    } else {
        sp_key_t *k = node_ikeys(n);
        for (uint32_t i = pos; i + 1 < num; i++) {
            sp_key_wr(k[i], k[i + 1]);
            SP_WR_REL(v[i].val, v[i + 1].val);
        }
    }
}

/*
 * Insert (key, s) at `pos`, shifting the tail right. The node must not be full. A leaf keeps the key's
 * head and tag (the whole key is the record's); an internal node keeps the key itself, which must be
 * owned (tree/keys.h): the node takes it.
 */
static inline void node_insert_at(node_t *n, uint32_t pos, sp_key_t key, slot_t s, const sp_kfn_t *kf)
{
    const unsigned w = SP_LW(kf);
    SP_ASSERT(n->num < node_cap(n, kf) && pos <= n->num);
    if (node_is_leaf(n)) {
        SP_TOUCH_PAR((char *)node_heads_w(n, w) + pos * w, (n->num - pos + 1) * w);    /* the tail moves (touch.h) */
        SP_TOUCH_PAR(node_slots_w(n, w) + pos, (n->num - pos + 1) * sizeof(slot_t));
        node_shift_right(n, w, pos, n->num);
        SP_TOUCH_PAR((char *)node_tags(n, w) + pos, n->num - pos + 1);
        node_tags_insert(n, w, pos, n->num, sp_tag(key));
        node_hd_set(n, w, pos, node_hkey(key, kf ? n->pfx : 0, w));
    } else {
        SP_TOUCH_PAR(node_ikeys(n) + pos, (n->num - pos + 1) * sizeof(sp_key_t));
        SP_TOUCH_PAR(node_slots_w(n, w) + pos, (n->num - pos + 1) * sizeof(slot_t));
        node_shift_right(n, w, pos, n->num);
        sp_key_wr(node_ikeys(n)[pos], key);
    }
    SP_WR_REL(node_slots_w(n, w)[pos].val, s.val);   /* release: the record behind a value is visible to its readers */
    SP_WR(n->num, n->num + 1);
}

/* remove the entry at `pos`, shifting the tail left (an internal key's copy is the caller's to retire first) */
static inline void node_remove_at(node_t *n, uint32_t pos, const sp_kfn_t *kf)
{
    const unsigned w = SP_LW(kf);
    SP_ASSERT(pos < n->num);
    SP_TOUCH_PAR(node_slots_w(n, w) + pos, (n->num - pos) * sizeof(slot_t));
    node_shift_left(n, w, pos, n->num);
    if (node_is_leaf(n)) {
        SP_TOUCH_PAR((char *)node_tags(n, w) + pos, n->num - pos);
        node_tags_remove(n, w, pos, n->num);
    }
    SP_WR(n->num, n->num - 1);
}

/*
 * Move entries [from, num) of src into the empty, private node dst on the same level (the data half of a
 * split). dst is unpublished (but see node_init), filled word by word; src only shrinks, which readers see
 * through num. Internal keys move with their copies (no new owner, no copy).
 */
static inline void node_move_tail(node_t *src, node_t *dst, uint32_t from, const sp_kfn_t *kf)
{
    const unsigned w = SP_LW(kf);
    SP_ASSERT(dst->num == 0 && from <= src->num && dst->level == src->level);
    uint32_t cnt = src->num - from;
    slot_t  *sv = node_slots_w(src, w), *dv = node_slots_w(dst, w);
    SP_TOUCH_PAR(sv + from, cnt * sizeof(slot_t));
    SP_TOUCH_PAR(dv, cnt * sizeof(slot_t));
    if (node_is_leaf(src)) {
        char *sk = node_heads_w(src, w), *dk = node_heads_w(dst, w);
        SP_TOUCH_PAR(sk + from * w, cnt * w);
        SP_TOUCH_PAR(dk, cnt * w);
        (void)sk; (void)dk;
        NODE_HEADS_AS(src, w, {
            __typeof__(k) dk2 = (__typeof__(k))node_heads_w(dst, w);
            for (uint32_t i = 0; i < cnt; i++) {
                SP_WR(dk2[i], k[from + i]);
                SP_WR_REL(dv[i].val, sv[from + i].val);
            }
        });
        SP_TOUCH_PAR((char *)node_tags(src, w) + from, cnt);
        SP_TOUCH_PAR(node_tags(dst, w), cnt);
        node_tags_copy(dst, src, w, from, cnt);
    } else {
        sp_key_t *sk = node_ikeys(src), *dk = node_ikeys(dst);
        SP_TOUCH_PAR(sk + from, cnt * sizeof(sp_key_t));
        SP_TOUCH_PAR(dk, cnt * sizeof(sp_key_t));
        for (uint32_t i = 0; i < cnt; i++) {
            sp_key_wr(dk[i], sk[from + i]);
            SP_WR_REL(dv[i].val, sv[from + i].val);
        }
    }
    SP_WR(dst->num, cnt);
    SP_WR(src->num, from);
}

/* ---- a leaf's prefix length (node.h) ---- */

/* a split takes a leaf's heads again from the records once its fences share this many more bytes than pfx */
#define SP_PFX_STEP 4

/* leaf of a tree with key_of, locked or private: its prefix length becomes p (larger), heads taken from the records */
static inline void node_leaf_heads_at(node_t *n, const sp_kfn_t *kf, unsigned p)
{
    const unsigned w  = SP_REC_W;
    const slot_t  *sl = node_vals(n, kf);
    SP_TOUCH_PAR(node_heads_w(n, w), n->num * w);
    for (uint32_t i = 0; i < n->num; i++) node_hd_set(n, w, i, node_hkey(node_record_key_(kf, sl[i].val), p, w));
    SP_WR(n->pfx, (uint16_t)p);
}

/*
 * Leaf, locked: its prefix length becomes p (smaller; its fences have just widened). The bytes [p, pfx)
 * that every key shared go back in front of each head; they are the lower fence's (it is unchanged and
 * shares them). No record is read.
 */
static inline void node_leaf_heads_widen(node_t *n, unsigned p)
{
    const unsigned w  = SP_REC_W;
    unsigned       d  = n->pfx - p;
    uint64_t       pb = sp_key_head(n->lo, p);              /* the lower fence's bytes from p on */
    SP_TOUCH_PAR(node_heads_w(n, w), n->num * w);
    for (uint32_t i = 0; i < n->num; i++) {
        uint64_t old = node_hd(n, w, i) << (64 - 8 * w);    /* the head's bytes, at the top of a word */
        uint64_t nw  = d >= 8 ? pb : (pb & ~(~(uint64_t)0 >> (8 * d))) | (old >> (8 * d));
        node_hd_set(n, w, i, w == 8 ? nw : nw >> (64 - 8 * w));
    }
    SP_WR(n->pfx, (uint16_t)p);
}


#endif
