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

/*
 * How many of the first `valid` words at p are < x, unsigned, the words `width` bytes wide (8 or 4,
 * a constant at every call), reading `lines` whole 64-byte lines from p. Sorted words: the first one
 * >= x. No branch depends on the words, so all the lines are loaded at once, and none is mispredicted
 * (a binary search waits for one line per probe, and mispredicts about every other). Vector loads are
 * plain loads, a benign race with the relaxed stores of a writer, as for the tags (tags.h): not under tsan.
 *
 *     words   | 03 | 09 | 0c | 41 | 52 | 77 | ... |        x = 0x41, valid = 6
 *     < x       1    1    1    0    0    0            count = 3: words[3] is the first >= x
 */
static inline uint32_t node_count_lt_(const void *p, unsigned width, uint32_t valid, uint32_t lines, uint64_t x)
{
    const unsigned per_line = 64 / width;
    uint32_t       count    = 0;
#if defined(__AVX512F__) && !defined(__SANITIZE_THREAD__)
    const __m512i xs = width == 8 ? _mm512_set1_epi64((long long)x) : _mm512_set1_epi32((int)(uint32_t)x);
    for (uint32_t c = 0; c < lines; c++, valid = valid > per_line ? valid - per_line : 0) {
        __m512i  line = _mm512_loadu_si512((const char *)p + 64 * c);
        uint32_t in   = valid >= per_line ? (uint32_t)((1ull << per_line) - 1) : (1u << valid) - 1;   /* below `valid` */
        uint32_t less = width == 8 ? _mm512_mask_cmplt_epu64_mask((__mmask8)in, line, xs)
                                   : _mm512_mask_cmplt_epu32_mask((__mmask16)in, line, xs);
        count += (uint32_t)__builtin_popcount(less);
    }
#elif SP_TAG_SIMD
    /* AVX2 compares signed: flipping the top bit of both sides turns that into the unsigned order */
    const __m256i flip = width == 8 ? _mm256_set1_epi64x((long long)0x8000000000000000ull) : _mm256_set1_epi32((int)0x80000000u);
    const __m256i xs   = _mm256_xor_si256(width == 8 ? _mm256_set1_epi64x((long long)x) : _mm256_set1_epi32((int)(uint32_t)x), flip);
    for (uint32_t c = 0; c < 2 * lines; c++, valid = valid > per_line / 2 ? valid - per_line / 2 : 0) {
        __m256i  half = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)((const char *)p + 32 * c)), flip);
        uint32_t less = width == 8 ? (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(xs, half)))
                                   : (uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpgt_epi32(xs, half)));
        uint32_t in   = valid >= per_line / 2 ? (1u << per_line / 2) - 1 : (1u << valid) - 1;
        count += (uint32_t)__builtin_popcount(less & in);
    }
#else
    for (uint32_t i = 0; i < lines * per_line; i++) {
        uint64_t word = width == 8 ? SP_RD(((const uint64_t *)p)[i]) : SP_RD(((const uint32_t *)p)[i]);
        count += (i < valid) & (word < x);
    }
#endif
    return count;
}

/* ---- exact searches (owner; may read key bytes) ---- */

/* first of a leaf's num heads that is >= key_head (its heads are sorted: how many are below it) */
static inline uint32_t node_heads_lb(node_t *n, unsigned width, uint32_t num, uint64_t key_head)
{
    SP_TOUCH(node_heads_w(n, width), num * width);
    return node_count_lt_(node_heads_w(n, width), width, num, (num * width + 63) / 64, key_head);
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
        uint32_t mid = lo + (hi - lo) / 2;
        if (sp_key_lt(node_record_key_(kf, SP_RD_ACQ(vals[mid].val)), key)) lo = mid + 1;
        else                                                               hi = mid;
    }
    return lo;
}

/*
 * Leaf: first position whose key is >= key, in [0, num]; `key` is present iff the result is < num and
 * that entry holds it (node_leaf_holds). Also the insertion point. Heads first; among equal heads, whole keys.
 */
static inline uint32_t node_leaf_lower_bound(node_t *n, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned width    = SP_LW(kf);
    uint64_t       key_head = node_hkey(key, kf ? n->pfx : 0, width);
    uint32_t       lo       = node_heads_lb(n, width, n->num, key_head);
    if (!kf || lo == n->num || node_hd(n, width, lo) != key_head) return lo;   /* 8-byte keys: an equal head is the key */
    return node_leaf_lb_ties(n, lo, n->num, key_head, key, kf);
}

/* leaf: whether entry pos (< num) holds key */
static inline int node_leaf_holds(node_t *n, uint32_t pos, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned width = SP_LW(kf);
    return node_hd(n, width, pos) == node_hkey(key, kf ? n->pfx : 0, width) &&
           sp_key_eq(node_leaf_key(kf, key.h, node_vals(n, kf)[pos].val), key);
}

/*
 * Internal, num separators: how many have a head < key_head (they come first). Reads sum, then the one
 * line of heads it picks; no branch depends on the data, so the loads of both go out together.
 *
 *     sum      | h0  h8  h16 h24 h32 |         lines = 5, key_head between h16 and h24
 *     below      1   1   1   0   0             line = 3 - 1 = 2: every head before h16 is below the key
 *     heads    | h16 h17 h18 h19 h20 h21 h22 h23 |
 *     below      1   1   1   1   0   0   0   0      result = 8 * 2 + 4
 *
 * A torn node (an optimistic reader, num clamped) gives some count <= num, which the caller's validation discards.
 */
static inline uint32_t node_iheads_lt(node_t *n, uint32_t num, uint64_t key_head)
{
    const uint64_t *sum = node_isum(n), *heads = node_iheads(n);
    uint32_t        lines = (num + SP_IBLK - 1) / SP_IBLK;
    SP_TOUCH(sum, lines * sizeof *sum);
    uint32_t below = node_count_lt_(sum, 8, lines, (SP_ISUM + 7) / 8, key_head);
    if (below == 0) return 0;
    uint32_t base = (below - 1) * SP_IBLK;
    __builtin_prefetch(node_kids(n) + base);                /* the child is one of these 8: its lines with the heads' */
    __builtin_prefetch(node_kids(n) + base + SP_IBLK - 1);
    SP_TOUCH(heads + base, SP_IBLK * sizeof *heads);
    return base + node_count_lt_(heads + base, 8, num - base, 1, key_head);
}

/* internal: index of the last separator <= key (separator 0 is the node's own lo, so a covered key has one) */
static inline uint32_t node_route(node_t *n, sp_key_t key)
{
    uint32_t lo = node_iheads_lt(n, n->num, key.h), hi = n->num;   /* first index with a separator > key */
    if (lo < hi && node_iheads(n)[lo] == key.h) {           /* separators with the key's head: whole keys */
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            SP_TOUCH(node_iheads(n) + mid, sizeof(uint64_t));
            if (sp_key_le(node_isep(n, mid), key)) lo = mid + 1;
            else                                   hi = mid;
        }
    }
    return lo ? lo - 1 : 0;
}

/* internal: first index with a separator >= key (where a separator goes) */
static inline uint32_t node_inner_lower_bound(node_t *n, sp_key_t key)
{
    uint32_t lo = node_iheads_lt(n, n->num, key.h), hi = n->num;
    if (lo < hi && node_iheads(n)[lo] == key.h) {
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (sp_key_lt(node_isep(n, mid), key)) lo = mid + 1;
            else                                   hi = mid;
        }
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

/* leaf: whether entry pos (head equal to key's) holds key; reads the record, so validates v first (-1: restart) */
static inline int node_leaf_tie_opt(node_t *n, uint64_t v, uint32_t pos, sp_key_t key, const sp_kfn_t *kf)
{
    if (__builtin_expect(!kf, 1)) return 1;                 /* 8-byte keys: equal heads, equal keys */
    return node_leaf_tie_rec_(n, v, pos, key, kf);
}

/* equal heads in a leaf of keys in records: whole keys, after validating (out of line) */
static __attribute__((noinline)) uint32_t node_leaf_lb_rec_(node_t *n, uint64_t v, uint32_t num, sp_key_t key, uint64_t key_head, const sp_kfn_t *kf, uint32_t lo)
{
    if (!vl_valid(&n->ctrl, v)) return SP_RESTART;
    return node_leaf_lb_ties(n, lo, num, key_head, key, kf);
}

/* leaf: first position whose key is >= key (see node_leaf_lower_bound), or SP_RESTART */
static inline uint32_t node_leaf_lower_bound_opt(node_t *n, uint64_t v, uint32_t num, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned width    = SP_LW(kf);
    uint64_t       key_head = node_hkey(key, kf ? SP_RD(n->pfx) : 0, width);
    uint32_t       lo       = node_heads_lb(n, width, num, key_head);
    if (__builtin_expect(kf != NULL, 0) && lo < num && node_hd(n, width, lo) == key_head)
        return node_leaf_lb_rec_(n, v, num, key, key_head, kf, lo);
    return lo;
}

/*
 * Position of `key` among the num entries of a leaf, num if it is absent, or SP_RESTART. Not an
 * insertion point: an insert needs node_leaf_lower_bound.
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
static inline uint32_t node_leaf_find_opt(node_t *n, uint64_t v, uint32_t num, sp_key_t key, const sp_kfn_t *kf)
{
    enum { GROUPS_MAX = (SP_CAP_MAX + 63) / 64 };           /* 64-entry groups, one mask word each */
    const unsigned  width     = SP_LW(kf);
    const uint32_t  tag_bytes = SP_LEAF_TAGB(width), groups = (tag_bytes / 8 + 7) / 8;
    const uint64_t *tag_words = node_tags(n, width);
    const uint64_t  low7      = 0x7F7F7F7F7F7F7F7Full;      /* the low 7 bits of every byte */
    const uint64_t  pattern   = 0x0101010101010101ull * sp_tag(key);   /* the key's tag in every byte */
    const uint64_t  key_head  = node_hkey(key, kf ? SP_RD(n->pfx) : 0, width);
    uint64_t        matches[GROUPS_MAX] = {0};
    SP_TOUCH(tag_words, tag_bytes);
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
    for (uint32_t group = 0; group < groups && 64 * group < num; group++) {
        uint64_t match = matches[group];
        if (num - 64 * group < 64) match &= ((uint64_t)1 << (num - 64 * group)) - 1;   /* not past num */
        for (; match; match &= match - 1) {                 /* each set bit, lowest first */
            uint32_t pos = 64 * group + (uint32_t)__builtin_ctzll(match);
            SP_TOUCH((char *)node_heads_w(n, width) + pos * width, width);
            if (node_hd(n, width, pos) != key_head) continue;
            int tie = node_leaf_tie_opt(n, v, pos, key, kf);
            if (tie < 0) return SP_RESTART;
            if (tie) return pos;
        }
    }
    return num;
}

/*
 * Internal: index of the last separator <= key, or SP_RESTART. The heads decide (node_iheads_lt) unless
 * one equals the key's; then whole keys, by binary search from there, and a separator longer than 8
 * bytes whose head equals the key's is compared byte by byte, after validating v.
 */
static inline uint32_t node_route_opt(node_t *n, uint64_t v, sp_key_t key)
{
    uint32_t num = node_clamp_inum(SP_RD(n->num));
    uint32_t lo  = node_iheads_lt(n, num, key.h), hi = num;
    if (lo < hi && SP_RD(node_iheads(n)[lo]) == key.h) {
        int validated = 0;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            SP_TOUCH(node_iheads(n) + mid, sizeof(uint64_t));
            sp_key_t sep = node_isep_rd(n, mid);
            if (sp_key_cmp_needs_bytes(sep, key) && !validated) {   /* its bytes are read below: the pointer must be good */
                if (!vl_valid(&n->ctrl, v)) return SP_RESTART;
                validated = 1;
            }
            if (sp_key_le(sep, key)) lo = mid + 1;
            else                     hi = mid;
        }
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
