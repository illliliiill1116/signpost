/*
 * search.h -- searches inside a node (part of node.h: include that).
 *
 * Access discipline. Two families of functions, kept apart on purpose:
 *
 *   EXACT       node_leaf_lower_bound, node_route, node_insert_at, ...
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
static inline void node_prefetch_heads(node_t *n, unsigned w, uint32_t num)
{
    const char *h = (const char *)node_heads_w(n, w);
    for (uint32_t off = 0; off < num * w; off += 128) __builtin_prefetch(h + off);
}

/*
 * First of a leaf's num heads that is >= kh, its lines fetched at once first. (A branch-free search was
 * slower: on a cold leaf its loads wait on each other, where a predicted branch loads ahead.)
 */
static inline uint32_t node_heads_lb(node_t *n, unsigned w, uint32_t num, uint64_t kh)
{
    uint32_t lo = 0, hi = num;
    node_prefetch_heads(n, w, num);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        SP_TOUCH((char *)node_heads_w(n, w) + mid * w, w);
        if (node_hd(n, w, mid) < kh) lo = mid + 1;
        else                         hi = mid;
    }
    return lo;
}


/*
 * Leaf: first position whose key is >= key, in [0, num]; `key` is present iff the result is < num and
 * that entry's key equals it. Also the insertion point. Heads first; among equal heads, whole keys.
 */
static inline uint32_t node_leaf_lower_bound(node_t *n, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned w = SP_LW(kf);
    uint64_t kh = node_hkey(key, kf ? n->pfx : 0, w);
    uint32_t lo = node_heads_lb(n, w, n->num, kh), hi;
    if (!kf || lo == n->num || node_hd(n, w, lo) != kh) return lo;   /* 8-byte keys: an equal head is the key */
    hi = n->num;
    for (uint32_t a = lo + 1; a < hi; ) {                   /* [lo, hi): the entries with key's head */
        uint32_t mid = a + (hi - a) / 2;
        if (node_hd(n, w, mid) == kh) a = mid + 1;
        else                          hi = mid;
    }
    while (lo < hi) {                                       /* equal heads: whole keys, binary on the records */
        uint32_t mid = lo + (hi - lo) / 2;
        if (sp_key_lt(node_record_key_(kf, node_vals(n, kf)[mid].val), key)) lo = mid + 1;
        else                                                                     hi = mid;
    }
    return lo;
}

/* leaf: the position of `key`, or num */
static inline uint32_t node_leaf_find(node_t *n, sp_key_t key, const sp_kfn_t *kf)
{
    uint32_t p = node_leaf_lower_bound(n, key, kf);
    uint64_t kh = node_hkey(key, kf ? n->pfx : 0, SP_LW(kf));
    return p < n->num && node_hd(n, SP_LW(kf), p) == kh && sp_key_eq(node_leaf_key(kf, key.h, node_vals(n, kf)[p].val), key) ? p : n->num;
}

/* internal: index of the last separator <= key (keys[0] is the node's own lo, so a covered key has one) */
static inline uint32_t node_route(node_t *n, sp_key_t key)
{
    const sp_key_t *k = node_ikeys(n);
    uint32_t lo = 0, hi = n->num;          /* first index with k[i] > key */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        SP_TOUCH(&k[mid], sizeof *k);
        if (sp_key_le(k[mid], key)) lo = mid + 1;
        else                        hi = mid;
    }
    return lo ? lo - 1 : 0;
}

/* internal: first index with keys[i] >= key (where a separator goes) */
static inline uint32_t node_inner_lower_bound(node_t *n, sp_key_t key)
{
    const sp_key_t *k = node_ikeys(n);
    uint32_t lo = 0, hi = n->num;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (sp_key_lt(k[mid], key)) lo = mid + 1;
        else                        hi = mid;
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
    sp_key_ref r   = kf->fn(val, kf->ctx);
    size_t     len = sp_key_len(key);
    if (r.len != len) return 0;
    if (len < 8) return sp_load_be_(r.p, len) == key.h;
    uint64_t x;
    memcpy(&x, r.p, 8);
    return __builtin_bswap64(x) == key.h && (len == 8 || memcmp((const char *)r.p + 8, sp_key_ptr(key) + 8, len - 8) == 0);
}

/* inline: in a tree with records this is every found get's path (kf is NULL in the other copies, where it is dead) */
static inline __attribute__((always_inline)) int node_leaf_tie_rec_(node_t *n, uint64_t v, uint32_t p, sp_key_t key, const sp_kfn_t *kf)
{
    uint64_t val = SP_RD_ACQ(node_vals(n, kf)[p].val);      /* acquire: its record is read */
    if (!vl_valid(&n->ctrl, v)) return -1;
    return node_record_eq_(kf, val, key);
}

/* leaf: whether entry p (head equal to key's) holds key; reads the record, so validates v first (-1: restart) */
static inline int node_leaf_tie_opt(node_t *n, uint64_t v, uint32_t p, sp_key_t key, const sp_kfn_t *kf)
{
    if (__builtin_expect(!kf, 1)) return 1;                 /* 8-byte keys: equal heads, equal keys */
    return node_leaf_tie_rec_(n, v, p, key, kf);
}

/* equal heads in a leaf of keys in records: whole keys, after validating (out of line) */
static __attribute__((noinline)) uint32_t node_leaf_lb_rec_(node_t *n, uint64_t v, uint32_t num, sp_key_t key, uint64_t kh, const sp_kfn_t *kf, uint32_t lo)
{
    const unsigned  w  = SP_REC_W;
    const slot_t   *sl = node_vals(n, kf);
    uint32_t        hi = num;
    if (!vl_valid(&n->ctrl, v)) return SP_RESTART;
    for (uint32_t a = lo + 1; a < hi; ) {                   /* [lo, hi): the entries with key's head */
        uint32_t mid = a + (hi - a) / 2;
        if (node_hd(n, w, mid) == kh) a = mid + 1;
        else                          hi = mid;
    }
    while (lo < hi) {                                       /* binary, on the records: all heads may be equal */
        uint32_t mid = lo + (hi - lo) / 2;
        if (sp_key_lt(node_record_key_(kf, SP_RD_ACQ(sl[mid].val)), key)) lo = mid + 1;
        else                                                             hi = mid;
    }
    return lo;
}

/* leaf: first position whose key is >= key (see node_leaf_lower_bound), or SP_RESTART */
static inline uint32_t node_leaf_lower_bound_opt(node_t *n, uint64_t v, uint32_t num, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned w = SP_LW(kf);
    uint64_t kh = node_hkey(key, kf ? SP_RD(n->pfx) : 0, w);
    uint32_t lo = node_heads_lb(n, w, num, kh);
    if (__builtin_expect(kf != NULL, 0) && lo < num && node_hd(n, w, lo) == kh) return node_leaf_lb_rec_(n, v, num, key, kh, kf, lo);
    return lo;
}

/*
 * Position of `key` among the num entries of a leaf, num if it is absent, or SP_RESTART. Compares the
 * key's tag with all tags, eight per word (an exact zero-byte test on tags ^ pattern), without a branch,
 * then checks the head (and, if the heads are equal and the keys can differ, the record) of every match
 * in order. Not an insertion point: an insert needs node_leaf_lower_bound.
 */
static inline uint32_t node_leaf_find_opt(node_t *n, uint64_t v, uint32_t num, sp_key_t key, const sp_kfn_t *kf)
{
    enum { GMAX = (SP_CAP_MAX + 63) / 64 };                 /* 64-entry groups */
    const unsigned  hw  = SP_LW(kf);
    const uint32_t  TB  = SP_LEAF_TAGB(hw), G = (TB / 8 + 7) / 8;
    const uint64_t *w   = node_tags(n, hw);
    const uint64_t  lo7 = 0x7F7F7F7F7F7F7F7Full, pat = 0x0101010101010101ull * sp_tag(key);
    const uint64_t  kh  = node_hkey(key, kf ? SP_RD(n->pfx) : 0, hw);
    uint64_t        mk[GMAX] = {0};
    SP_TOUCH(w, TB);
#if SP_TAG_SIMD
    /* 32 tags per compare. Vector loads are plain loads: a benign race with the relaxed word stores
     * of a writer (the result is discarded unless the version validates), so not under tsan. They
     * may read up to 31 bytes past the tags, into the heads; matches there are masked off by num. */
    const __m256i tv = _mm256_set1_epi8((char)sp_tag(key));
    for (uint32_t i = 0; i < (TB + 31) / 32; i++) {
        __m256i x = _mm256_loadu_si256((const __m256i *)((const char *)w + 32 * i));
        mk[i / 2] |= (uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, tv)) << (32 * (i % 2));
    }
    (void)lo7; (void)pat;
#else
    for (uint32_t i = 0; i < TB / 8; i++) {                 /* every word, no branches: a match mask, one bit per entry */
        uint64_t x = SP_RD(w[i]) ^ pat;
        uint64_t z = ~(((x & lo7) + lo7) | x | lo7) >> 7;    /* 1 in every byte of x that is zero */
        mk[i / 8] |= ((z * 0x0102040810204080ull) >> 56) << (8 * (i % 8));
    }
#endif
    for (uint32_t g = 0; g < G && 64 * g < num; g++) {
        uint64_t m = mk[g];
        if (num - 64 * g < 64) m &= ((uint64_t)1 << (num - 64 * g)) - 1;
        for (; m; m &= m - 1) {
            uint32_t p = 64 * g + (uint32_t)__builtin_ctzll(m);
            SP_TOUCH((char *)node_heads_w(n, hw) + p * hw, hw);
            if (node_hd(n, hw, p) != kh) continue;
            int t = node_leaf_tie_opt(n, v, p, key, kf);
            if (t < 0) return SP_RESTART;
            if (t) return p;
        }
    }
    return num;
}

/*
 * Internal: index of the last separator <= key, or SP_RESTART. A separator whose head equals the key's
 * and that is longer than 8 bytes is compared byte by byte, after validating v.
 */
static inline uint32_t node_route_opt(node_t *n, uint64_t v, sp_key_t key)
{
    sp_key_t *k = node_ikeys(n);
    uint32_t  lo = 0, hi = node_clamp_inum(SP_RD(n->num));
    int       ok = 0;                                        /* v validated */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        SP_TOUCH(&k[mid], sizeof *k);
        sp_key_t s = sp_key_rd(k[mid]);
        if (sp_key_cmp_needs_bytes(s, key) && !ok) {
            if (!vl_valid(&n->ctrl, v)) return SP_RESTART;
            ok = 1;
        }
        if (sp_key_le(s, key)) lo = mid + 1;
        else                   hi = mid;
    }
    return lo ? lo - 1 : 0;
}

/* equal heads: the rest of node_fence_le_opt (the fence's second word, and maybe its bytes) */
static __attribute__((noinline)) int node_fence_le_tie_(node_t *n, uint64_t v, const sp_key_t *f, uint64_t fh, sp_key_t key)
{
    sp_key_t fence = {fh, __atomic_load_n(&f->pl, __ATOMIC_RELAXED)};
    if (sp_key_cmp_needs_bytes(fence, key) && !vl_valid(&n->ctrl, v)) return -1;
    return sp_key_cmp_tie_(fence, key) <= 0;
}

/*
 * *f <= key for a fence of n (lo or hi) read under v, or -1: restart (bytes needed and v failed). The head
 * alone decides unless it equals the key's; only then is the rest of the fence read.
 */
static inline int node_fence_le_opt(node_t *n, uint64_t v, const sp_key_t *f, sp_key_t key)
{
    uint64_t fh = __atomic_load_n(&f->h, __ATOMIC_RELAXED);
    if (__builtin_expect(fh != key.h, 1)) return fh < key.h;
    return node_fence_le_tie_(n, v, f, fh, key);
}

#endif
