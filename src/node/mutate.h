/* mutate.h -- changing a node: the caller holds its lock, or the node is private (part of node.h: include that) */
#ifndef SP_NODE_MUTATE_H
#define SP_NODE_MUTATE_H

static inline uint32_t node_cap(const node_t *n, const sp_kfn_t *kf) { return n->level == 0 ? node_leaf_cap(kf) : (uint32_t)SP_ICAP; }

/* open a hole at `pos` (num entries in use): leaf heads and values, or internal keys and children */
static inline void node_shift_right(node_t *n, unsigned width, uint32_t pos, uint32_t num)
{
    slot_t *slots = node_slots_w(n, width);
    if (SP_SHIFT_BYTES && node_is_leaf(n)) {
        char *head_bytes = node_heads_w(n, width);
        if (pos < num) {                                    /* (an append moves nothing: no calls) */
            memmove(head_bytes + (pos + 1) * width, head_bytes + pos * width, (num - pos) * width);
            memmove(&slots[pos + 1], &slots[pos], (num - pos) * sizeof *slots);
        }
    } else if (node_is_leaf(n)) {
        NODE_HEADS_AS(n, width, for (uint32_t i = num; i > pos; i--) {
            SP_WR(heads[i], heads[i - 1]);
            SP_WR_REL(slots[i].val, slots[i - 1].val);
        });
    } else {
        uint64_t *heads = node_iheads(n), *pls = node_ipls(n);
        for (uint32_t i = num; i > pos; i--) {
            SP_WR(heads[i], heads[i - 1]);
            SP_WR(pls[i], pls[i - 1]);
            SP_WR_REL(slots[i].val, slots[i - 1].val);
        }
    }
}

/* close the hole at `pos` */
static inline void node_shift_left(node_t *n, unsigned width, uint32_t pos, uint32_t num)
{
    slot_t *slots = node_slots_w(n, width);
    if (SP_SHIFT_BYTES && node_is_leaf(n)) {
        char *head_bytes = node_heads_w(n, width);
        if (pos + 1 < num) {
            memmove(head_bytes + pos * width, head_bytes + (pos + 1) * width, (num - pos - 1) * width);
            memmove(&slots[pos], &slots[pos + 1], (num - pos - 1) * sizeof *slots);
        }
    } else if (node_is_leaf(n)) {
        NODE_HEADS_AS(n, width, for (uint32_t i = pos; i + 1 < num; i++) {
            SP_WR(heads[i], heads[i + 1]);
            SP_WR_REL(slots[i].val, slots[i + 1].val);
        });
    } else {
        uint64_t *heads = node_iheads(n), *pls = node_ipls(n);
        for (uint32_t i = pos; i + 1 < num; i++) {
            SP_WR(heads[i], heads[i + 1]);
            SP_WR(pls[i], pls[i + 1]);
            SP_WR_REL(slots[i].val, slots[i + 1].val);
        }
    }
}

/*
 * Internal: sum[j] = heads[SP_IBLK * j] again for every line of heads from the one holding `pos` on, after
 * the heads from pos on have moved. (Entries past num are left as they are: a search never reads them.)
 */
static inline void node_isum_fix(node_t *n, uint32_t pos)
{
    uint64_t *sum = node_isum(n), *heads = node_iheads(n);
    SP_TOUCH_PAR(sum + pos / SP_IBLK, ((n->num + SP_IBLK - 1) / SP_IBLK - pos / SP_IBLK) * sizeof *sum);
    for (uint32_t j = pos / SP_IBLK; j * SP_IBLK < n->num; j++) SP_WR(sum[j], heads[j * SP_IBLK]);
}

/*
 * Insert (key, s) at `pos`, shifting the tail right. The node must not be full. A leaf keeps the key's
 * head and tag (the whole key is the record's); an internal node keeps the key itself, which must be
 * owned (tree/keys.h): the node takes it.
 */
static inline void node_insert_at(node_t *n, uint32_t pos, sp_key_t key, slot_t s, const sp_kfn_t *kf)
{
    const unsigned width = SP_LW(kf);
    SP_ASSERT(n->num < node_cap(n, kf) && pos <= n->num);
    if (node_is_leaf(n)) {
        SP_TOUCH_PAR((char *)node_heads_w(n, width) + pos * width, (n->num - pos + 1) * width);    /* the tail moves (touch.h) */
        SP_TOUCH_PAR(node_slots_w(n, width) + pos, (n->num - pos + 1) * sizeof(slot_t));
        node_shift_right(n, width, pos, n->num);
        SP_TOUCH_PAR((char *)node_tags(n, width) + pos, n->num - pos + 1);
        node_tags_insert(n, width, pos, n->num, sp_tag(key));
        node_hd_set(n, width, pos, node_hkey(key, kf ? n->pfx : 0, width));
    } else {
        SP_TOUCH_PAR(node_iheads(n) + pos, (n->num - pos + 1) * sizeof(uint64_t));
        SP_TOUCH_PAR(node_ipls(n) + pos, (n->num - pos + 1) * sizeof(uint64_t));
        SP_TOUCH_PAR(node_slots_w(n, width) + pos, (n->num - pos + 1) * sizeof(slot_t));
        node_shift_right(n, width, pos, n->num);
        node_isep_wr(n, pos, key);
    }
    SP_WR_REL(node_slots_w(n, width)[pos].val, s.val);   /* release: the record behind a value is visible to its readers */
    SP_WR(n->num, n->num + 1);
    if (!node_is_leaf(n)) node_isum_fix(n, pos);
}

/* remove the entry at `pos`, shifting the tail left (an internal key's copy is the caller's to retire first) */
static inline void node_remove_at(node_t *n, uint32_t pos, const sp_kfn_t *kf)
{
    const unsigned width = SP_LW(kf);
    SP_ASSERT(pos < n->num);
    SP_TOUCH_PAR(node_slots_w(n, width) + pos, (n->num - pos) * sizeof(slot_t));
    node_shift_left(n, width, pos, n->num);
    if (node_is_leaf(n)) {
        SP_TOUCH_PAR((char *)node_tags(n, width) + pos, n->num - pos);
        node_tags_remove(n, width, pos, n->num);
    } else {
        SP_TOUCH_PAR(node_iheads(n) + pos, (n->num - pos) * sizeof(uint64_t));
        SP_TOUCH_PAR(node_ipls(n) + pos, (n->num - pos) * sizeof(uint64_t));
    }
    SP_WR(n->num, n->num - 1);
    if (!node_is_leaf(n)) node_isum_fix(n, pos);
}

/*
 * Move entries [from, num) of src into the empty, private node dst on the same level (the data half of a
 * split). dst is unpublished (but see node_init), filled word by word; src only shrinks, which readers see
 * through num. Internal keys move with their copies (no new owner, no copy).
 */
static inline void node_move_tail(node_t *src, node_t *dst, uint32_t from, const sp_kfn_t *kf)
{
    const unsigned width = SP_LW(kf);
    SP_ASSERT(dst->num == 0 && from <= src->num && dst->level == src->level);
    uint32_t count = src->num - from;
    slot_t  *src_slots = node_slots_w(src, width), *dst_slots = node_slots_w(dst, width);
    SP_TOUCH_PAR(src_slots + from, count * sizeof(slot_t));
    SP_TOUCH_PAR(dst_slots, count * sizeof(slot_t));
    if (node_is_leaf(src)) {
        SP_TOUCH_PAR((char *)node_heads_w(src, width) + from * width, count * width);
        SP_TOUCH_PAR(node_heads_w(dst, width), count * width);
        NODE_HEADS_AS(src, width, {
            __typeof__(heads) dst_heads = (__typeof__(heads))node_heads_w(dst, width);
            for (uint32_t i = 0; i < count; i++) {
                SP_WR(dst_heads[i], heads[from + i]);
                SP_WR_REL(dst_slots[i].val, src_slots[from + i].val);
            }
        });
        SP_TOUCH_PAR((char *)node_tags(src, width) + from, count);
        SP_TOUCH_PAR(node_tags(dst, width), count);
        node_tags_copy(dst, src, width, from, count);
    } else {
        uint64_t *src_heads = node_iheads(src), *dst_heads = node_iheads(dst);
        uint64_t *src_pls = node_ipls(src), *dst_pls = node_ipls(dst);
        SP_TOUCH_PAR(src_heads + from, count * sizeof(uint64_t));
        SP_TOUCH_PAR(src_pls + from, count * sizeof(uint64_t));
        SP_TOUCH_PAR(dst_heads, count * sizeof(uint64_t));
        SP_TOUCH_PAR(dst_pls, count * sizeof(uint64_t));
        for (uint32_t i = 0; i < count; i++) {
            SP_WR(dst_heads[i], src_heads[from + i]);
            SP_WR(dst_pls[i], src_pls[from + i]);
            SP_WR_REL(dst_slots[i].val, src_slots[from + i].val);
        }
    }
    SP_WR(dst->num, count);
    SP_WR(src->num, from);
    if (!node_is_leaf(dst)) node_isum_fix(dst, 0);     /* src keeps its first lines: their sum entries stand */
}

/* ---- a leaf's prefix length (node.h) ---- */

/* a split takes a leaf's heads again from the records once its fences share this many more bytes than pfx */
#define SP_PFX_STEP 4

/* leaf of a tree with key_of, locked or private: its prefix length becomes p (larger), heads taken from the records */
static inline void node_leaf_heads_at(node_t *n, const sp_kfn_t *kf, unsigned p)
{
    const unsigned width = SP_REC_W;
    const slot_t  *vals  = node_vals(n, kf);
    SP_TOUCH_PAR(node_heads_w(n, width), n->num * width);
    for (uint32_t i = 0; i < n->num; i++) node_hd_set(n, width, i, node_hkey(node_record_key_(kf, vals[i].val), p, width));
    SP_WR(n->pfx, (uint16_t)p);
}

/*
 * Leaf, locked: its prefix length becomes p (smaller; its fences have just widened). The bytes [p, pfx)
 * that every key shared go back in front of each head; they are the lower fence's (it is unchanged and
 * shares them). No record is read.
 *
 *     key            | shared prefix ......... | rest of the key ...
 *     old head (4 B)  <------- pfx -------->   [ h0 h1 h2 h3 ]
 *     new head (4 B)  <-- p -->[ s0 s1 | h0 h1 ]                      dropped = pfx - p = 2 bytes
 *                               ^ from the lower fence   ^ the old head, moved down by `dropped` bytes
 */
static inline void node_leaf_heads_widen(node_t *n, unsigned p)
{
    const unsigned width   = SP_REC_W;
    unsigned       dropped = n->pfx - p;                    /* prefix bytes that come back into the heads */
    uint64_t       shared  = sp_key_head(n->lo, p);         /* the lower fence's bytes from p on, at the top of a word */
    SP_TOUCH_PAR(node_heads_w(n, width), n->num * width);
    for (uint32_t i = 0; i < n->num; i++) {
        uint64_t old  = node_hd(n, width, i) << (64 - 8 * width);   /* the head's bytes, at the top of a word */
        /* the top `dropped` bytes from the fence, then the old head's bytes after them (all fence bytes if 8+) */
        uint64_t full = dropped >= 8 ? shared : (shared & ~(~(uint64_t)0 >> (8 * dropped))) | (old >> (8 * dropped));
        node_hd_set(n, width, i, width == 8 ? full : full >> (64 - 8 * width));   /* back to `width` bytes */
    }
    SP_WR(n->pfx, (uint16_t)p);
}


#endif
