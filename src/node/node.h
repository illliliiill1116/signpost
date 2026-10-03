/*
 * node.h -- node layout and in-node operations.
 *
 * The tree is a B+tree whose nodes on every level are also a singly linked
 * list ("next"), left to right. Level 0 holds the entries (leaves); an entry
 * (k, child) at level l >= 1 routes keys >= k to `child`.
 *
 * Every node covers [lo, hi):
 *   lo  -- its lower fence. FIXED for the whole life of the node: nodes never
 *          merge leftwards, so nothing ever moves lo. The first node of each
 *          level (the sentinel) has lo == SP_KEY_MIN.
 *   hi  -- the fence of its right neighbour, i.e. next->lo (SP_KEY_MAX at the end).
 *          It shrinks when the node splits and grows when a neighbour is
 *          absorbed into it.
 *
 * Consequences the rest of the design leans on:
 *   - Height only grows (root split); it is bounded by SP_MAX_HEIGHT below.
 *   - A leaf may be empty and an internal separator may name a deleted key
 *     ("ghost"): only a leaf decides whether a key is present.
 *
 * Keys (key.h) are byte strings. Fences and separators are whole keys (sp_key_t, 16 bytes; longer than
 * 8 bytes: a pointer to a copy the node owns, tree/keys.h). A leaf keeps only each entry's head: 8 bytes
 * of the key from the leaf's prefix length `pfx` on. pfx is at most the length of the common prefix of its
 * fences, which every key in [lo, hi) shares (docs/leaf.md P2). The whole key is the record's, read
 * through the tree's key_of (sp_kfn_t below) when two heads are equal. A tree without key_of holds 8-byte
 * keys, whose head is the key: its leaves keep pfx 0. A split narrows a leaf, so its fences may come to
 * share more; once they share SP_PFX_STEP bytes more than pfx (half a head that says nothing), the heads
 * are taken again from the records (node_leaf_heads_at). An unlink widens a leaf; if its fences now share
 * fewer than pfx bytes, the prefix bytes go back in front of the heads (node_leaf_heads_widen).
 *
 * Memory layout (SP_NODE_SIZE bytes):
 *
 *     leaf:      [ header | tags[cap] (pad to 8; SP_TAG_ON only) | heads[cap] (w bytes each) | vals[cap] ]
 *     internal:  [ header | keys[SP_ICAP] | kids[SP_ICAP] ]
 *
 * A leaf's head width w is the tree's: 8 bytes for a tree of 8-byte keys (its heads are its keys), and
 * SP_REC_W for a tree with key_of (docs/leaf.md P3: past the prefix, fewer bytes tell keys apart, and the
 * records settle ties), so cap is SP_CAP or SP_CAP_REC. Every leaf function takes the tree's kf, and
 * w = SP_LW(kf) is a constant once a caller's kf is (the fast paths are compiled for each). The tags come
 * first, in the cache line the header shares (a get reads the header anyway): values first instead cost a
 * get on 8-byte keys 7%.
 *
 * Values are stored with release and read with acquire wherever their record may be read (key_of, or
 * the caller of get / scan): a record must be complete before its value can be seen.
 *
 * Tags (SP_FEAT_LEAF_TAGS): tags[i] = sp_tag(key i) for i < num, a 1-byte hash of the whole key, kept in
 * step with the heads by every mutation below. node_leaf_find_opt compares a key's tag with all of them
 * at once and checks only the entries whose tag matches. The tags are stored and loaded as whole uint64
 * words (relaxed atomics, like every other shared word), so readers race with nothing. Heads and values,
 * keys and children are separate arrays so a search touches only heads / keys.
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
#ifndef SP_NODE_H
#define SP_NODE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "signpost.h"
#include "base/config.h"
#include "base/key.h"
#include "base/lock.h"
#include "base/util.h"

struct node;
typedef union {
    uint64_t     val;   /* leaf */
    struct node *kid;   /* internal */
} slot_t;

typedef struct node {
    vlock_t      ctrl;
    struct node *next;
    sp_key_t     lo;      /* sp_key_rd / sp_key_wr */
    sp_key_t     hi;
    uint16_t     num;     /* entries in use */
    uint16_t     pfx;     /* leaf of a tree with key_of: where its heads start, <= the common prefix of lo and hi; else 0 */
    uint16_t     level;   /* 0 = leaf; SP_LEVEL_DEAD once unlinked */
    uint16_t     owner;   /* id of the owning index: node memory is shared and reused */
    uint64_t     body[];
} node_t;

#define SP_LEVEL_DEAD 0xDEADu

/* the whole key of a leaf entry: the record's, through key_of (NULL: 8-byte keys, the head is the key) */
typedef struct {
    sp_key_of_fn fn;
    void        *ctx;
} sp_kfn_t;

/* a split takes a leaf's heads again from the records once its fences share this many more bytes than pfx */
#define SP_PFX_STEP 4

/* the head of key in a leaf whose prefix length is p: the key's bytes from p on */
static inline uint64_t node_head_at(sp_key_t key, unsigned p) { return p ? sp_key_head(key, p) : key.h; }
/* the same, w bytes wide (the head a leaf with w-byte heads stores) */
static inline uint64_t node_hkey(sp_key_t key, unsigned p, unsigned w)
{
    uint64_t h = node_head_at(key, p);
    return w == 8 ? h : h >> (64 - 8 * w);
}

/* an optimistic search that had to stop: the node changed (or was never what it seemed) */
#define SP_RESTART UINT32_MAX

/*
 * Entries per node. A leaf with w-byte heads: the tags (padded to 8), the heads, the values (from the next
 * multiple of 8): up to 7 bytes are set aside for each padding.
 */
#define SP_HDR      offsetof(node_t, body)
#define SP_LEAF_CAP(w)       ((SP_NODE_SIZE - SP_HDR - 7 - (SP_TAG_ON ? 7 : 0)) / ((w) + sizeof(slot_t) + (SP_TAG_ON ? 1 : 0)))
#define SP_LEAF_TAGB(w)      (SP_TAG_ON ? (SP_LEAF_CAP(w) + 7) & ~(size_t)7 : 0)   /* bytes of tags, from body */
#define SP_LEAF_HEADS_OFF(w) SP_LEAF_TAGB(w)                                       /* from body */
#define SP_LEAF_VALS_OFF(w)  ((SP_LEAF_HEADS_OFF(w) + SP_LEAF_CAP(w) * (w) + 7) & ~(size_t)7)
#define SP_REC_W    SP_LEAF_HEAD_BYTES                     /* head width of a tree with key_of (config.h) */
#define SP_LW(kf)   ((kf) ? (unsigned)SP_REC_W : 8u)        /* the head width of a tree, from its kf */
#define SP_CAP      SP_LEAF_CAP(8)                         /* a leaf of 8-byte keys */
#define SP_CAP_REC  SP_LEAF_CAP(SP_REC_W)                  /* a leaf of a tree with key_of */
#define SP_CAP_MAX  (SP_CAP > SP_CAP_REC ? SP_CAP : SP_CAP_REC)
#define SP_ICAP     ((SP_NODE_SIZE - SP_HDR) / (sizeof(sp_key_t) + sizeof(slot_t)))
#define SP_MINCAP   (SP_CAP < SP_CAP_REC ? (SP_CAP < SP_ICAP ? SP_CAP : SP_ICAP) : (SP_CAP_REC < SP_ICAP ? SP_CAP_REC : SP_ICAP))
#define SP_KIDS_OFF  (SP_ICAP * sizeof(sp_key_t))                           /* internal, from body */

/*
 * Upper bound on tree height, derived, never configured.
 *
 * A node splits at its median, so both halves hold >= CAP/2 entries, and a
 * new level appears only when a root that is full splits.
 * Nodes are named by SP_ARENA_BITS-bit indices, so at most 2^SP_ARENA_BITS of
 * them exist. Even with fanout SP_MINCAP/2, height h needs (SP_MINCAP/2)^(h-1)
 * nodes; the +2 is slack for the sentinel path and rounding. Growth code still
 * checks this at run time (fail fast rather than overflow the descent arrays).
 */
#define SP_MIN_FANOUT_LOG2 (31 - __builtin_clz((unsigned)(SP_MINCAP / 2)))
#define SP_MAX_HEIGHT      (SP_ARENA_BITS / SP_MIN_FANOUT_LOG2 + 2)

_Static_assert(SP_HDR % 8 == 0, "body must be 8-byte aligned");
_Static_assert(sizeof(node_t) == SP_HDR, "body must be the last member");
_Static_assert(SP_REC_W == 8 || SP_REC_W == 4 || SP_REC_W == 2, "SP_LEAF_HEAD_BYTES: 8, 4 or 2");
_Static_assert(SP_HDR + SP_LEAF_VALS_OFF(8) + SP_CAP * sizeof(slot_t) <= SP_NODE_SIZE, "leaf entries overflow the node");
_Static_assert(SP_HDR + SP_LEAF_VALS_OFF(SP_REC_W) + SP_CAP_REC * sizeof(slot_t) <= SP_NODE_SIZE, "leaf entries overflow the node");
_Static_assert(SP_HDR + SP_KIDS_OFF + SP_ICAP * sizeof(slot_t) <= SP_NODE_SIZE, "internal entries overflow the node");
_Static_assert(SP_MINCAP >= 8, "SP_NODE_SIZE too small: splits need room");
_Static_assert(SP_CAP_MAX < ((uint32_t)1 << 16), "node.num / positions assume < 64K entries");
_Static_assert(SP_MAX_HEIGHT >= 2 && SP_MAX_HEIGHT <= 16, "SP_MAX_HEIGHT out of range");

/* leaf with w-byte heads: SP_LEAF_TAGB(w) / 8 words, byte i = tag of entry i */
static inline uint64_t *node_tags(node_t *n, unsigned w) { (void)w; return n->body; }
static inline void     *node_heads_w(node_t *n, unsigned w) { return (char *)n->body + SP_LEAF_HEADS_OFF(w); }
static inline uint64_t *node_heads(node_t *n) { return node_heads_w(n, 8); }   /* a leaf of 8-byte keys */
static inline sp_key_t *node_ikeys(node_t *n) { return (sp_key_t *)n->body; }
/* a leaf's values (w-byte heads; the tree's kf), an internal node's children, or whichever n has */
static inline slot_t   *node_vals_w(node_t *n, unsigned w) { return (slot_t *)((char *)n->body + SP_LEAF_VALS_OFF(w)); }
static inline slot_t   *node_vals(node_t *n, const sp_kfn_t *kf) { return node_vals_w(n, SP_LW(kf)); }
static inline slot_t   *node_kids(node_t *n) { return (slot_t *)((char *)n->body + SP_KIDS_OFF); }
static inline slot_t   *node_slots_w(node_t *n, unsigned w) { return n->level == 0 ? node_vals_w(n, w) : node_kids(n); }
static inline slot_t   *node_slots(node_t *n, const sp_kfn_t *kf) { return node_slots_w(n, SP_LW(kf)); }

/* head i of a leaf with w-byte heads (a relaxed load: optimistic readers use it too) */
static inline uint64_t node_hd(node_t *n, unsigned w, uint32_t i)
{
    void *h = node_heads_w(n, w);
    return w == 8 ? SP_RD(((uint64_t *)h)[i]) : w == 4 ? SP_RD(((uint32_t *)h)[i]) : SP_RD(((uint16_t *)h)[i]);
}
static inline void node_hd_set(node_t *n, unsigned w, uint32_t i, uint64_t x)
{
    void *h = node_heads_w(n, w);
    if (w == 8)      SP_WR(((uint64_t *)h)[i], x);
    else if (w == 4) SP_WR(((uint32_t *)h)[i], (uint32_t)x);
    else             SP_WR(((uint16_t *)h)[i], (uint16_t)x);
}
/* run BODY with k: the heads of leaf n as an array of w-byte words (one loop per width, the loop as if typed) */
#define NODE_HEADS_AS(n, w, BODY)                                                         \
    do {                                                                                  \
        if ((w) == 8)      { uint64_t *k = (uint64_t *)node_heads_w((n), 8); BODY; }      \
        else if ((w) == 4) { uint32_t *k = (uint32_t *)node_heads_w((n), 4); BODY; }      \
        else               { uint16_t *k = (uint16_t *)node_heads_w((n), 2); BODY; }      \
    } while (0)

static inline uint32_t node_leaf_cap(const sp_kfn_t *kf) { return kf ? (uint32_t)SP_CAP_REC : (uint32_t)SP_CAP; }
static inline int       node_is_leaf(const node_t *n) { return n->level == 0; }

/* a record's key, through key_of: out of line, so the 8-byte-key paths stay small (registers, not spills) */
static __attribute__((noinline)) sp_key_t node_record_key_(const sp_kfn_t *kf, uint64_t val)
{
    sp_key_ref r = kf->fn(val, kf->ctx);
    return sp_key_from_bytes(r.p, r.len);
}

/* the whole key of a leaf entry with this head and value */
static inline sp_key_t node_leaf_key(const sp_kfn_t *kf, uint64_t head, uint64_t val)
{
    if (__builtin_expect(!kf, 1)) return sp_key_from_u64(head);
    return node_record_key_(kf, val);
}

#if SP_FEAT_LEAF_TAGS
#if defined(__AVX2__) && !defined(__SANITIZE_THREAD__)
#  include <immintrin.h>
#  define SP_TAG_SIMD 1
#else
#  define SP_TAG_SIMD 0
#endif
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "node_leaf_find_opt reads tag i as byte i % 8 of word i / 8");

/* the fingerprint of a key: the top byte of its hash */
static inline uint8_t sp_tag(sp_key_t k) { return (uint8_t)(sp_key_hash(k) >> 56); }

/*
 * The tag updates below shift the tag bytes inside whole words (byte i of the tags is byte i % 8 of
 * word i / 8), reading each word once and storing it once. Writers only (the node is locked or private).
 */

/* open tag position p among m tags and put t there */
static inline void node_tags_insert(node_t *n, unsigned hw, uint32_t p, uint32_t m, uint8_t t)
{
    uint64_t *w = node_tags(n, hw);
    uint32_t  a = p / 8, z = m / 8;                         /* words a..z change */
    for (uint32_t i = z; i > a; i--) SP_WR(w[i], SP_RD(w[i]) << 8 | SP_RD(w[i - 1]) >> 56);
    uint64_t  x = SP_RD(w[a]), lo = ((uint64_t)1 << (8 * (p % 8))) - 1;
    SP_WR(w[a], (x & lo) | (uint64_t)t << (8 * (p % 8)) | (x & ~lo) << 8);
}

/* close tag position p among m tags */
static inline void node_tags_remove(node_t *n, unsigned hw, uint32_t p, uint32_t m)
{
    uint64_t *w = node_tags(n, hw);
    uint32_t  a = p / 8, z = (m - 1) / 8;                   /* words a..z change */
    uint64_t  x = SP_RD(w[a]), lo = ((uint64_t)1 << (8 * (p % 8))) - 1;
    uint64_t  nx = a < z ? SP_RD(w[a + 1]) : 0;
    SP_WR(w[a], (x & lo) | ((x >> 8) & ~lo) | nx << 56);
    for (uint32_t i = a + 1; i <= z; i++) SP_WR(w[i], SP_RD(w[i]) >> 8 | (i < z ? SP_RD(w[i + 1]) << 56 : 0));
}

/* tags [from, from + cnt) of src become tags [0, cnt) of dst */
static inline void node_tags_copy(node_t *dst, const node_t *src, unsigned hw, uint32_t from, uint32_t cnt)
{
    const uint64_t *s = node_tags((node_t *)src, hw);
    uint64_t       *d = node_tags(dst, hw);
    uint32_t        q = from / 8, b = 8 * (from % 8);
    for (uint32_t j = 0; j * 8 < cnt; j++) {
        uint64_t x = SP_RD(s[q + j]) >> b;
        if (b && q + j + 1 < SP_LEAF_TAGB(hw) / 8) x |= SP_RD(s[q + j + 1]) << (64 - b);
        SP_WR(d[j], x);
    }
}
#endif

/*
 * Prepare a fresh node. `num` starts at 0; ctrl is left alone (versions keep
 * counting). The node is unpublished, but its memory is not private: a stale
 * pointer (a hint entry, a reader that outlived the node's previous life) may
 * still be loading these fields, so they are written with SP_WR like any other
 * shared word. Such a reader fails version validation; the stores must merely
 * not be a data race. lo and hi are owned keys (tree/keys.h): the node takes them.
 */
static inline void node_init(node_t *n, unsigned level, sp_key_t lo, sp_key_t hi)
{
    SP_TOUCH(n, sizeof *n);
    SP_WR(n->next, NULL);
    sp_key_wr(n->lo, lo);
    sp_key_wr(n->hi, hi);
    SP_WR(n->num, 0);
    SP_WR(n->pfx, 0);
    SP_WR(n->level, (uint16_t)level);
}

/* the node's key range contains `key` */
static inline int node_covers(const node_t *n, sp_key_t key)
{
    return sp_key_le(n->lo, key) && sp_key_lt(key, n->hi);
}

/* ---- exact searches (owner; may read key bytes) ---- */

/*
 * Leaf: first position whose key is >= key, in [0, num]; `key` is present iff the result is < num and
 * that entry's key equals it. Also the insertion point. Heads first; among equal heads, whole keys.
 */
static inline uint32_t node_leaf_lower_bound(node_t *n, sp_key_t key, const sp_kfn_t *kf)
{
    const unsigned w = SP_LW(kf);
    uint64_t kh = node_hkey(key, kf ? n->pfx : 0, w);
    uint32_t lo = 0, hi = n->num;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        SP_TOUCH((char *)node_heads_w(n, w) + mid * w, w);
        if (node_hd(n, w, mid) < kh) lo = mid + 1;
        else                         hi = mid;
    }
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
    uint32_t lo = 0, hi = num;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        SP_TOUCH((char *)node_heads_w(n, w) + mid * w, w);
        if (node_hd(n, w, mid) < kh) lo = mid + 1;
        else                         hi = mid;
    }
    if (__builtin_expect(kf != NULL, 0) && lo < num && node_hd(n, w, lo) == kh) return node_leaf_lb_rec_(n, v, num, key, kh, kf, lo);
    return lo;
}

#if SP_FEAT_LEAF_TAGS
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
#endif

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

/* ---- mutation (caller holds the lock, or the node is private) ---- */

static inline uint32_t node_cap(const node_t *n, const sp_kfn_t *kf) { return n->level == 0 ? node_leaf_cap(kf) : (uint32_t)SP_ICAP; }

/* open a hole at `pos` (num entries in use): leaf heads and values, or internal keys and children */
static inline void node_shift_right(node_t *n, unsigned w, uint32_t pos, uint32_t num)
{
    slot_t *v = node_slots_w(n, w);
    if (node_is_leaf(n)) {
#if SP_FEAT_ATOMIC_COPY
        NODE_HEADS_AS(n, w, for (uint32_t i = num; i > pos; i--) {
            SP_WR(k[i], k[i - 1]);
            SP_WR_REL(v[i].val, v[i - 1].val);
        });
#else
        char *k = node_heads_w(n, w);
        memmove(k + (pos + 1) * w, k + pos * w, (num - pos) * w);
        memmove(v + pos + 1, v + pos, (num - pos) * sizeof *v);
#endif
    } else {
        sp_key_t *k = node_ikeys(n);
#if SP_FEAT_ATOMIC_COPY
        for (uint32_t i = num; i > pos; i--) {
            sp_key_wr(k[i], k[i - 1]);
            SP_WR_REL(v[i].val, v[i - 1].val);
        }
#else
        memmove(k + pos + 1, k + pos, (num - pos) * sizeof *k);
        memmove(v + pos + 1, v + pos, (num - pos) * sizeof *v);
#endif
    }
}

/* close the hole at `pos` */
static inline void node_shift_left(node_t *n, unsigned w, uint32_t pos, uint32_t num)
{
    slot_t *v = node_slots_w(n, w);
    if (node_is_leaf(n)) {
#if SP_FEAT_ATOMIC_COPY
        NODE_HEADS_AS(n, w, for (uint32_t i = pos; i + 1 < num; i++) {
            SP_WR(k[i], k[i + 1]);
            SP_WR_REL(v[i].val, v[i + 1].val);
        });
#else
        char *k = node_heads_w(n, w);
        memmove(k + pos * w, k + (pos + 1) * w, (num - pos - 1) * w);
        memmove(v + pos, v + pos + 1, (num - pos - 1) * sizeof *v);
#endif
    } else {
        sp_key_t *k = node_ikeys(n);
#if SP_FEAT_ATOMIC_COPY
        for (uint32_t i = pos; i + 1 < num; i++) {
            sp_key_wr(k[i], k[i + 1]);
            SP_WR_REL(v[i].val, v[i + 1].val);
        }
#else
        memmove(k + pos, k + pos + 1, (num - pos - 1) * sizeof *k);
        memmove(v + pos, v + pos + 1, (num - pos - 1) * sizeof *v);
#endif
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
#if SP_FEAT_LEAF_TAGS
        SP_TOUCH_PAR((char *)node_tags(n, w) + pos, n->num - pos + 1);
        node_tags_insert(n, w, pos, n->num, sp_tag(key));
#endif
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
#if SP_FEAT_LEAF_TAGS
    if (node_is_leaf(n)) {
        SP_TOUCH_PAR((char *)node_tags(n, w) + pos, n->num - pos);
        node_tags_remove(n, w, pos, n->num);
    }
#endif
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
#if SP_FEAT_ATOMIC_COPY
        NODE_HEADS_AS(src, w, {
            __typeof__(k) dk2 = (__typeof__(k))node_heads_w(dst, w);
            for (uint32_t i = 0; i < cnt; i++) {
                SP_WR(dk2[i], k[from + i]);
                SP_WR_REL(dv[i].val, sv[from + i].val);
            }
        });
#else
        memcpy(dk, sk + from * w, cnt * w);
        memcpy(dv, sv + from, cnt * sizeof(slot_t));
#endif
#if SP_FEAT_LEAF_TAGS
        SP_TOUCH_PAR((char *)node_tags(src, w) + from, cnt);
        SP_TOUCH_PAR(node_tags(dst, w), cnt);
        node_tags_copy(dst, src, w, from, cnt);
#endif
    } else {
        sp_key_t *sk = node_ikeys(src), *dk = node_ikeys(dst);
        SP_TOUCH_PAR(sk + from, cnt * sizeof(sp_key_t));
        SP_TOUCH_PAR(dk, cnt * sizeof(sp_key_t));
#if SP_FEAT_ATOMIC_COPY
        for (uint32_t i = 0; i < cnt; i++) {
            sp_key_wr(dk[i], sk[from + i]);
            SP_WR_REL(dv[i].val, sv[from + i].val);
        }
#else
        memcpy(dk, sk + from, cnt * sizeof(sp_key_t));
        memcpy(dv, sv + from, cnt * sizeof(slot_t));
#endif
    }
    SP_WR(dst->num, cnt);
    SP_WR(src->num, from);
}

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
