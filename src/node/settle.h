/*
 * settle.h -- a leaf's tail put in order (part of node.h: include that; the tail: node.h).
 *
 * node_leaf_append writes an entry after the last; node_leaf_settle sorts the tail [sorted, num) into the
 * sorted entries before it. Both are for the leaf's owner (its lock, or a private node), as mutate.h.
 *
 *     before    | 12 31 40 57 68 | 44 09 61 |        sorted = 5, a tail of 3 in the order they came
 *     after     | 09 12 31 40 44 57 61 68 |          sorted = num = 8
 *
 * A short tail is settled an entry at a time, each as an insert into a sorted leaf always was: a search
 * and a move (a scan that meets the one key inserted since the last scan does what that insert left out).
 * A long one in one go (node_leaf_settle_merge_): the tail is sorted by head, merged with the sorted
 * entries, and the leaf written once. In a tree with key_of equal heads are put in order by their records
 * (node_leaf_settle_ties_): those of a run of equal heads are read together, not one compare at a time.
 */
#ifndef SP_NODE_SETTLE_H
#define SP_NODE_SETTLE_H

/* a tail shorter than this is settled an entry at a time; from this on, by one merge of the whole leaf */
enum { SP_SETTLE_MERGE = 4 };

/* a run of equal heads with this many sorted entries per tail entry, or fewer, has all its records read at once */
enum { SP_SETTLE_READ_ALL = 16 };

/* leaf, locked or private, with room: (key, val) after its last entry. A key above every other of a leaf with no tail is in its place. */
static inline void node_leaf_append(node_t *n, sp_key_t key, uint64_t val, const sp_kfn_t *kf)
{
    const unsigned width = SP_LW(kf);
    const uint32_t num   = n->num;
    const uint64_t head  = node_hkey(key, kf ? n->pfx : 0, width);
    SP_ASSERT(node_is_leaf(n) && num < node_leaf_cap(kf));
    node_tags_insert(n, width, num, num, sp_tag(key));
    node_hd_set(n, width, num, head);
    SP_WR_REL(node_vals_w(n, width)[num].val, val);         /* release: as node_insert_at */
    if (n->sorted == num && (!num || node_hd(n, width, num - 1) < head)) SP_WR(n->sorted, num + 1);   /* a greater head: a greater key */
    SP_WR(n->num, num + 1);
}

/* a short tail: its entries taken out, then each put in at its place among the sorted */
static inline void node_leaf_settle_few_(node_t *n, const sp_kfn_t *kf)
{
    const unsigned width = SP_LW(kf);
    const uint32_t count = n->num - n->sorted;
    uint64_t heads[SP_SETTLE_MERGE], vals[SP_SETTLE_MERGE];
    uint8_t  tags[SP_SETTLE_MERGE];
    node_leaf_take(n, width, n->sorted, count, heads, vals, tags);
    for (uint32_t i = n->num; i > n->sorted; i--) node_tags_remove(n, width, i - 1, i);
    SP_WR(n->num, n->sorted);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t pos = node_leaf_lower_bound(n, node_leaf_key(kf, heads[i], vals[i]), kf);
        node_leaf_open_(n, width, pos, heads[i], vals[i], tags[i]);
    }
}

/*
 * A long tail: order[0, num) lists the leaf's entries (positions in heads / vals) by head, and in each run
 * of equal heads the entries that were sorted (positions below `sorted`, in key order) before those of the
 * tail. Put the tail's in their places by their records. Two passes: first the records the second will
 * compare are read, one after the other with nothing waiting on them, so their cache misses overlap; then
 * each run's tail entries are inserted, by binary search, among the entries before them. A long sorted
 * run that meets a few tail entries has only the records the searches ask for read.
 */
static __attribute__((noinline)) void node_leaf_settle_ties_(const sp_kfn_t *kf, const uint64_t *heads, const uint64_t *vals,
                                                             uint16_t *order, uint32_t num, uint32_t sorted)
{
    sp_key_t keys[SP_CAP_REC];
    uint8_t  have[SP_CAP_REC] = {0};
#define SETTLE_KEY(e) (have[e] ? keys[e] : (have[e] = 1, keys[e] = node_record_key_(kf, vals[e])))
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t from = 0, to; from < num; from = to) {
            for (to = from + 1; to < num && heads[order[to]] == heads[order[from]]; to++) {}
            if (to - from < 2 || order[to - 1] < sorted) continue;   /* one entry, or no tail entry among them */
            uint32_t tail_from = from;
            while (order[tail_from] < sorted) tail_from++;
            if (pass == 0) {
                int all = tail_from - from <= SP_SETTLE_READ_ALL * (to - tail_from);
                for (uint32_t i = all ? from : tail_from; i < to; i++) (void)SETTLE_KEY(order[i]);
                continue;
            }
            for (uint32_t i = tail_from; i < to; i++) {              /* order[from, i) is in key order */
                uint16_t entry = order[i];
                sp_key_t key   = SETTLE_KEY(entry);
                uint32_t lo = from, hi = i;
                while (lo < hi) {
                    uint32_t mid = lo + (hi - lo) / 2;
                    if (sp_key_lt(SETTLE_KEY(order[mid]), key)) lo = mid + 1;
                    else                                        hi = mid;
                }
                memmove(&order[lo + 1], &order[lo], (i - lo) * sizeof *order);
                order[lo] = entry;
            }
        }
    }
#undef SETTLE_KEY
}

/*
 * A long tail: one merge of the whole leaf. Its entries are taken out, the tail's positions sorted by
 * head and merged with the sorted entries by head, and the leaf is written again in that order. (Moving
 * the entries inside the node instead, from the last one down, so that those below the tail's lowest key
 * stay, was no faster: two plain copies are loops the compiler vectorizes.)
 */
static inline void node_leaf_settle_merge_(node_t *n, const sp_kfn_t *kf)
{
    const unsigned width = SP_LW(kf);
    const uint32_t num = n->num, sorted = n->sorted, count = num - sorted;
    uint64_t heads[SP_CAP_MAX], vals[SP_CAP_MAX], new_heads[SP_CAP_MAX], new_vals[SP_CAP_MAX];
    uint8_t  tags[SP_CAP_MAX], new_tags[SP_CAP_MAX];
    uint16_t tail[SP_CAP_MAX], order[SP_CAP_MAX];
    node_leaf_take(n, width, 0, num, heads, vals, tags);
    /* the tail's positions by head: a shell sort (at most a leaf of them) */
    static const uint32_t gaps[] = {57, 23, 10, 4, 1};
    for (uint32_t i = 0; i < count; i++) tail[i] = (uint16_t)(sorted + i);
    for (unsigned g = 0; g < sizeof gaps / sizeof *gaps; g++) {
        uint32_t gap = gaps[g];
        for (uint32_t i = gap; i < count; i++) {
            uint16_t entry = tail[i];
            uint32_t j = i;
            for (; j >= gap && heads[tail[j - gap]] > heads[entry]; j -= gap) tail[j] = tail[j - gap];
            tail[j] = entry;
        }
    }
    /* merged with the sorted entries by head; of equal heads, the sorted entries first */
    int ties = 0;
    for (uint32_t s = 0, t = 0, out = 0; out < num; out++) {
        if (t == count || (s < sorted && heads[s] <= heads[tail[t]])) {
            ties |= t < count && heads[s] == heads[tail[t]];
            order[out] = (uint16_t)s++;
        } else {
            ties |= t + 1 < count && heads[tail[t + 1]] == heads[tail[t]];
            order[out] = tail[t++];
        }
    }
    if (kf && ties) node_leaf_settle_ties_(kf, heads, vals, order, num, sorted);   /* 8-byte keys: no two heads are equal */
    for (uint32_t i = 0; i < num; i++) {
        new_heads[i] = heads[order[i]];
        new_vals[i]  = vals[order[i]];
        new_tags[i]  = tags[order[i]];
    }
    node_leaf_set(n, width, new_heads, new_vals, new_tags, num, num);
}

/* leaf, locked or private: its tail sorted into the entries before it, so that all of them are in key order */
static inline void node_leaf_settle(node_t *n, const sp_kfn_t *kf)
{
    SP_ASSERT(node_is_leaf(n) && n->sorted <= n->num);
    if (n->sorted == n->num) return;
    if (n->num - n->sorted < SP_SETTLE_MERGE) node_leaf_settle_few_(n, kf);
    else                                      node_leaf_settle_merge_(n, kf);
}

#endif
