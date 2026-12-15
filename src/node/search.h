/*
 * search.h -- searches inside a node (part of node.h: include that).
 *
 * Access discipline. Two families of functions, kept apart on purpose:
 *
 *   EXACT       node_leaf_lower_bound, node_leaf_holds, node_route, node_insert_at, ...
 *               Plain loads; may only be called on a node the caller owns (a
 *               private node, or one whose lock it holds, or a quiescent tree).
 *               Stores go through SP_WR, because lock-free readers may be
 *               loading the same words. They never need to defend against a
 *               torn node, and may read key bytes.
 *   OPTIMISTIC  *_opt
 *               For lock-free readers: every shared load is SP_RD, every index
 *               is clamped, and the result means nothing until the caller has
 *               validated the node's version (vl_valid). They read key bytes
 *               (a key's copy, a record through key_of) only after validating
 *               the version they are given, and return SP_RESTART if it fails:
 *               a pointer read from a torn or recycled node may point anywhere.
 *
 * Names: `width` is a leaf's head width in bytes (layout.h), `key_head` the key's head in that leaf.
 */
#ifndef SP_NODE_SEARCH_H
#define SP_NODE_SEARCH_H

/* an optimistic search that had to stop: the node changed (or was never what it seemed) */
#define SP_RESTART UINT32_MAX

/* ---- exact searches (owner; may read key bytes) ---- */

/*
 * The heads of a leaf about to be searched, at once: a binary search on a cold leaf then waits for
 * about one miss, not one per probe. Every other line: the adjacent-line prefetcher brings its pair, and a
 * prefetch of every line (or of the values the insert shifts as well) cost a hot leaf more than it saved.
 */
static inline void node_prefetch_heads(node_t *n, unsigned width, uint32_t num)
{
    const char *heads = (const char *)node_heads_w(n, width);
    for (uint32_t off = 0; off < num * width; off += 128) __builtin_prefetch(heads + off);
}

/*
 * First of a leaf's num heads that is >= key_head, its lines fetched at once first. (A branch-free search
 * was slower: on a cold leaf its loads wait on each other, where a predicted branch loads ahead.)
 */
static inline uint32_t node_heads_lb(node_t *n, unsigned width, uint32_t num, uint64_t key_head)
{
    uint32_t lo = 0, hi = num;
    node_prefetch_heads(n, width, num);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (node_hd(n, width, mid) < key_head) lo = mid + 1;
        else                                   hi = mid;
    }
    return lo;
}

/*
 * A leaf of keys in records, entries [lo, num), entry lo's head equal to the key's: the first position
 * whose whole key is >= key. The entries with that head come first, then binary search on their records
 * (all of them may share the head). Reads records: an optimistic caller validates its version first. The
 * acquire loads of the values are what an optimistic reader needs, and no harm to an exact one.
 *
 *     heads     | 0x41 | 0x52 | 0x52 | 0x52 | 0x52 | 0x60 |       key_head = 0x52
 *                       lo                         hi             1. [lo, hi): the run of equal heads
 *                       \______ records compared ______/          2. binary search on the whole keys
 *
 * Two steps of the binary search at a time: the records of a probe and of both probes that may follow it
 * are read together. Each record is a cache miss, and a search that waits for one before it knows the next
 * waits for them one after the other: on URLs an insert compares five records of its leaf (the heads of
 * neighbouring keys are mostly equal), and that chain was half of the insert.
 */
static inline uint32_t node_leaf_lb_ties(node_t *n, uint32_t lo, uint32_t num, uint64_t key_head, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned width = SP_REC_W;
    const slot_t  *vals  = node_vals(n, kf);
    uint32_t       hi    = num;
    for (uint32_t probe = lo + 1; probe < hi; ) {           /* hi: the end of the run of equal heads */
        uint32_t mid = probe + (hi - probe) / 2;
        if (node_hd(n, width, mid) == key_head) probe = mid + 1;
        else                                     hi = mid;
    }
    while (lo < hi) {
        uint32_t mid   = lo + (hi - lo) / 2;
        uint32_t left  = lo + (mid - lo) / 2, right = mid + 1 + (hi - mid - 1) / 2;   /* the next probe, either way */
        sp_key_t below = left < mid ? node_record_key_(kf, SP_RD_ACQ(vals[left].val)) : SP_KEY_MIN;
        sp_key_t above = right < hi ? node_record_key_(kf, SP_RD_ACQ(vals[right].val)) : SP_KEY_MIN;
        sp_key_t at    = node_record_key_(kf, SP_RD_ACQ(vals[mid].val));
        if (sp_key_lt(at, key)) {
            lo = mid + 1;
            if (right < hi) { if (sp_key_lt(above, key)) lo = right + 1; else hi = right; }
        } else {
            hi = mid;
            if (left < mid) { if (sp_key_lt(below, key)) lo = left + 1; else hi = left; }
        }
    }
    return lo;
}

/*
 * Whether key ends inside its head in a leaf (prefix length pfx, heads of `width` bytes: key_head), on a
 * byte that is not zero. Every key of the leaf with that head then starts with key, so it is key or above
 * it, and key's place is before them all: no record is read to tell. (A head is padded with zeros, so only
 * a last byte that is not zero shows where the key ends: "a" and "a\0" have one head.) Integer keys kept
 * in records end in their heads once a leaf's keys share their first bytes: a scan from one then reads
 * no record at all.
 */
static inline int node_head_holds_key_(sp_key_t key, unsigned pfx, unsigned width, uint64_t key_head)
{
    size_t len = sp_key_len(key);
    if (len <= pfx || len > pfx + width) return 0;
    return ((key_head >> (8 * (pfx + width - len))) & 0xFF) != 0;
}

/*
 * Leaf: first position among its sorted entries whose key is >= key, in [0, sorted] (a settled leaf: all
 * its entries; the tail is in no order, node.h). `key` is among them iff the result is < sorted and that
 * entry holds it (node_leaf_holds). Also where the key goes in. Heads first; among equal heads, whole keys.
 */
static inline uint32_t node_leaf_lower_bound(node_t *n, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned width    = SP_LW(kf);
    const uint32_t sorted   = n->sorted;
    uint64_t       key_head = node_hkey(key, kf ? n->pfx : 0, width);
    uint32_t       lo       = node_heads_lb(n, width, sorted, key_head);
    if (!kf || lo == sorted || node_hd(n, width, lo) != key_head) return lo;   /* 8-byte keys: an equal head is the key */
    if (node_head_holds_key_(key, n->pfx, width, key_head)) return lo;
    return node_leaf_lb_ties(n, lo, sorted, key_head, key, kf);
}

/* leaf: whether entry pos (< num) holds key */
static inline int node_leaf_holds(node_t *n, uint32_t pos, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned width = SP_LW(kf);
    return node_hd(n, width, pos) == node_hkey(key, kf ? n->pfx : 0, width) &&
           sp_key_eq(node_leaf_key(kf, key.h, node_vals(n, kf)[pos].val), key);
}

/*
 * Internal nodes compare a key covered by the node (it shares the node's prefix) with separator i by
 * their heads at pfx (layout.h), and through the whole separator only where those are equal.
 */

/* internal: index of the last separator <= key (keys[0] is the node's own lo, so a covered key has one) */
static inline uint32_t node_route(node_t *n, sp_key_t key)
{
    const sp_key_t *seps = node_ikeys(n);
    const uint64_t *heads = node_iheads(n), key_head = sp_key_head(key, n->pfx);
    uint32_t lo = 0, hi = n->num;          /* first index with seps[i] > key */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (heads[mid] != key_head ? heads[mid] < key_head : sp_key_le(seps[mid], key)) lo = mid + 1;
        else                                                                            hi = mid;
    }
    return lo ? lo - 1 : 0;
}

/* internal: first index with keys[i] >= key (where a separator goes) */
static inline uint32_t node_inner_lower_bound(node_t *n, sp_key_t key)
{
    const sp_key_t *seps = node_ikeys(n);
    const uint64_t *heads = node_iheads(n), key_head = sp_key_head(key, n->pfx);
    uint32_t lo = 0, hi = n->num;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (heads[mid] != key_head ? heads[mid] < key_head : sp_key_lt(seps[mid], key)) lo = mid + 1;
        else                                                                           hi = mid;
    }
    return lo;
}

/* ---- optimistic (see header): results valid only after vl_valid ---- */

/* a torn num can be anything; never let it index outside the arrays */
static inline uint32_t node_clamp_num(uint32_t num, const sp_kfn_t *kf) { return num > node_leaf_cap(kf) ? node_leaf_cap(kf) : num; }
static inline uint32_t node_clamp_inum(uint32_t num) { return num > SP_ICAP ? (uint32_t)SP_ICAP : num; }

/* whether val's record holds key (a user key), comparing the record's bytes in place */
static inline __attribute__((always_inline)) int node_record_eq_(const sp_kfn_t *kf, uint64_t val, sp_key_t key)
{
    sp_key_ref rec = kf->fn(val, kf->ctx);
    size_t     len = sp_key_len(key);
    if (rec.len != len) return 0;
    if (len < 8) return sp_load_be_(rec.p, len) == key.h;
    uint64_t first8;
    memcpy(&first8, rec.p, 8);                              /* the head first: a mismatch there is the common case */
    return __builtin_bswap64(first8) == key.h && (len == 8 || memcmp((const char *)rec.p + 8, sp_key_ptr(key) + 8, len - 8) == 0);
}

/* inline: in a tree with records this is every found get's path (kf is NULL in the other copies, where it is dead) */
static inline __attribute__((always_inline)) int node_leaf_tie_rec_(node_t *n, uint64_t v, uint32_t pos, sp_key_t key, const sp_kfn_t *kf)
{
    uint64_t val = SP_RD_ACQ(node_vals(n, kf)[pos].val);    /* acquire: its record is read */
    if (!vl_valid(&n->ctrl, v)) return -1;
    return node_record_eq_(kf, val, key);
}

/* equal heads in a leaf of keys in records: whole keys, after validating (out of line) */
static __attribute__((noinline)) uint32_t node_leaf_lb_rec_(node_t *n, uint64_t v, uint32_t num, sp_key_t key, uint64_t key_head, const sp_kfn_t *kf, uint32_t lo)
{
    if (!vl_valid(&n->ctrl, v)) return SP_RESTART;
    return node_leaf_lb_ties(n, lo, num, key_head, key, kf);
}

/* a leaf read with no tail (num == sorted): first position whose key is >= key (see node_leaf_lower_bound), or SP_RESTART */
static inline uint32_t node_leaf_lower_bound_opt(node_t *n, uint64_t v, uint32_t num, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned width    = SP_LW(kf);
    const unsigned pfx      = kf ? SP_RD(n->pfx) : 0;
    uint64_t       key_head = node_hkey(key, pfx, width);
    uint32_t       lo       = node_heads_lb(n, width, num, key_head);
    if (__builtin_expect(kf != NULL, 0) && lo < num && node_hd(n, width, lo) == key_head && !node_head_holds_key_(key, pfx, width, key_head))
        return node_leaf_lb_rec_(n, v, num, key, key_head, kf, lo);
    return lo;
}

/*
 * The first entry at or after `from` whose tag and head are key's, num if none: node_leaf_find_opt's
 * search (the heads only; for keys in records, equal heads still need the record).
 *
 *     tags      | 3a | 91 | 07 | 91 | c4 | 91 | ...      the key's tag: 91
 *     matches     0    1    0    1    0    1   ...      one bit per entry, made without a branch
 *     check       .   head .   head .   head           in order, the head of each match (and, when
 *                                                       the heads are equal and keys can differ, its record)
 *
 * The match mask: with AVX2, 32 tags per compare (movemask of a byte-equal); without, 8 tags per word,
 * with an exact zero-byte test on tags ^ (the tag in every byte), then a multiply that gathers the top
 * bit of each byte into one byte.
 */
static inline __attribute__((always_inline)) uint32_t node_leaf_heads_find_(node_t *n, uint32_t num, sp_key_t key, const sp_kfn_t *kf, uint32_t from)
{
    enum { GROUPS_MAX = (SP_CAP_MAX + 63) / 64 };           /* 64-entry groups, one mask word each */
    const unsigned  width     = SP_LW(kf);
    const uint32_t  tag_bytes = SP_LEAF_TAGB(width), groups = (tag_bytes / 8 + 7) / 8;
    const uint64_t *tag_words = node_tags(n, width);
    const uint64_t  low7      = 0x7F7F7F7F7F7F7F7Full;      /* the low 7 bits of every byte */
    const uint64_t  pattern   = 0x0101010101010101ull * sp_tag(key);   /* the key's tag in every byte */
    const uint64_t  key_head  = node_hkey(key, kf ? SP_RD(n->pfx) : 0, width);
    uint64_t        matches[GROUPS_MAX] = {0};
#if SP_TAG_SIMD
    /* 32 tags per compare. Vector loads are plain loads: a benign race with the relaxed word stores
     * of a writer (the result is discarded unless the version validates), so not under tsan. They
     * may read up to 31 bytes past the tags, into the heads; matches there are masked off by num. */
    const __m256i tag_vec = _mm256_set1_epi8((char)sp_tag(key));
    for (uint32_t i = 0; i < (tag_bytes + 31) / 32; i++) {
        __m256i chunk = _mm256_loadu_si256((const __m256i *)((const char *)tag_words + 32 * i));
        uint32_t bits = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, tag_vec));   /* bit j: byte j equal */
        matches[i / 2] |= (uint64_t)bits << (32 * (i % 2));
    }
    (void)low7; (void)pattern;
#else
    for (uint32_t i = 0; i < tag_bytes / 8; i++) {          /* every word, no branches */
        uint64_t diff = SP_RD(tag_words[i]) ^ pattern;      /* a byte is 0 where the tag matches */
        /* 0x80 in every byte of diff that is zero: (diff & low7) + low7 sets bit 7 of every byte whose low 7
           bits are not all zero, | diff sets it where bit 7 itself is set, | low7 fills the rest; what stays
           clear after ~ is bit 7 of the zero bytes (exact: no carry crosses a byte) */
        uint64_t zero_bytes = ~(((diff & low7) + low7) | diff | low7);
        /* gather bit 7 of each byte into the top byte (byte k's lands at bit 56 + k), then down to 8 bits */
        uint64_t byte_mask  = ((zero_bytes >> 7) * 0x0102040810204080ull) >> 56;
        matches[i / 8] |= byte_mask << (8 * (i % 8));
    }
#endif
    for (uint32_t group = from / 64; group < groups && 64 * group < num; group++) {
        uint64_t match = matches[group];
        if (num - 64 * group < 64) match &= ((uint64_t)1 << (num - 64 * group)) - 1;   /* not past num */
        if (from > 64 * group) match &= ~(uint64_t)0 << (from - 64 * group);           /* not before from */
        for (; match; match &= match - 1) {                 /* each set bit, lowest first */
            uint32_t pos = 64 * group + (uint32_t)__builtin_ctzll(match);
            if (node_hd(n, width, pos) == key_head) return pos;
        }
    }
    return num;
}

/* equal heads, another key (rare): the next entries with the key's head, their records compared */
static __attribute__((noinline)) uint32_t node_leaf_find_more_(node_t *n, uint64_t v, uint32_t num, sp_key_t key, const sp_kfn_t *kf, uint32_t pos)
{
    for (pos = node_leaf_heads_find_(n, num, key, kf, pos); pos < num; pos = node_leaf_heads_find_(n, num, key, kf, pos + 1)) {
        int tie = node_leaf_tie_rec_(n, v, pos, key, kf);
        if (tie) return tie < 0 ? SP_RESTART : pos;
    }
    return num;
}

/*
 * Position of `key` among the num entries of a leaf, sorted or of its tail alike, num if it is absent, or
 * SP_RESTART. The record of the first equal head is compared here, outside the search: fewer registers
 * are live across key_of, so fewer are spilled (a get's instructions are what limits how many gets the
 * CPU overlaps).
 */
static inline uint32_t node_leaf_find_opt(node_t *n, uint64_t v, uint32_t num, sp_key_t key, const sp_kfn_t *kf)
{
    uint32_t pos = node_leaf_heads_find_(n, num, key, kf, 0);
    if (!kf || pos >= num) return pos;                       /* 8-byte keys: equal heads, equal keys */
    int tie = node_leaf_tie_rec_(n, v, pos, key, kf);
    if (tie) return tie < 0 ? SP_RESTART : pos;
    return node_leaf_find_more_(n, v, num, key, kf, pos + 1);
}

/*
 * Internal: index of the last separator <= key, or SP_RESTART. Heads first; a separator whose head equals
 * the key's is read whole, and one longer than 8 bytes whose first 8 equal the key's too is compared byte
 * by byte, after validating v. (A torn pfx gives wrong heads, never a bad read: v fails.)
 */
static __attribute__((noinline)) int node_route_tie_(node_t *n, uint64_t v, uint32_t mid, sp_key_t key, int *validated)
{
    sp_key_t sep = sp_key_rd(node_ikeys(n)[mid]);
    if (sp_key_cmp_needs_bytes(sep, key) && !*validated) {   /* its bytes are read below: the pointer must be good */
        if (!vl_valid(&n->ctrl, v)) return -1;
        *validated = 1;
    }
    return sp_key_le(sep, key);
}

static inline uint32_t node_route_opt(node_t *n, uint64_t v, sp_key_t key)
{
    const uint64_t *heads    = node_iheads(n);
    const uint64_t  key_head = sp_key_head(key, SP_RD(n->pfx));
    uint32_t        lo = 0, hi = node_clamp_inum(SP_RD(n->num));
    int             validated = 0;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint64_t head = SP_RD(heads[mid]);
        int      le   = head != key_head ? head < key_head : node_route_tie_(n, v, mid, key, &validated);
        if (le < 0) return SP_RESTART;
        if (le) lo = mid + 1;
        else    hi = mid;
    }
    return lo ? lo - 1 : 0;
}

/* equal heads: the rest of node_fence_le_opt (the fence's second word, and maybe its bytes) */
static __attribute__((noinline)) int node_fence_le_tie_(node_t *n, uint64_t v, const sp_key_t *fence_field, uint64_t fence_head, sp_key_t key)
{
    sp_key_t fence = {fence_head, __atomic_load_n(&fence_field->pl, __ATOMIC_RELAXED)};
    if (sp_key_cmp_needs_bytes(fence, key) && !vl_valid(&n->ctrl, v)) return -1;
    return sp_key_cmp_tie_(fence, key) <= 0;
}

/*
 * *fence_field <= key for a fence of n (lo or hi) read under v, or -1: restart (bytes needed and v failed).
 * The head alone decides unless it equals the key's; only then is the rest of the fence read.
 */
static inline int node_fence_le_opt(node_t *n, uint64_t v, const sp_key_t *fence_field, sp_key_t key)
{
    uint64_t fence_head = __atomic_load_n(&fence_field->h, __ATOMIC_RELAXED);
    if (__builtin_expect(fence_head != key.h, 1)) return fence_head < key.h;
    return node_fence_le_tie_(n, v, fence_field, fence_head, key);
}

#endif
