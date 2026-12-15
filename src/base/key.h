/*
 * key.h -- the key policy: everything the tree needs to know about keys.
 *
 * A key is a byte string of 1..SP_KEY_MAX_LEN bytes, ordered by memcmp, a prefix before its
 * extensions (docs/keys.md). An integer key is its 8 bytes big-endian, so their order is the numeric
 * order. sp_key_t is opaque outside this file: nothing else compares keys with operators or spells
 * their representation.
 *
 * Representation (16 bytes, passed in two registers):
 *   h    bytes [0, 8) big-endian, zero past the end ("the head")
 *   pl   bits 0..54: pointer to all of the key's bytes, NULL when they fit in h (length <= 8);
 *        bit 55: +infinity; bits 56..63: the length
 * Comparisons look at heads first and read bytes only when two heads are equal and both keys are
 * longer than 8 bytes (sp_key_cmp_needs_bytes); an integer key never needs memory.
 *
 * The pointer is borrowed: a key handed to the tree points into the caller's bytes (or a record, for
 * keys the tree reads through key_of) for the duration of a call. Keys the tree stores (node fences,
 * separators) own a copy (tree/keys.h).
 *
 *   SP_KEY_MIN / SP_KEY_MAX   the sentinels: the empty string (every level's first lower fence) and
 *                             +infinity (the last upper fence). Not user keys.
 *   sp_key_from_u64 / sp_key_u64    an integer key and back (8-byte keys only)
 *   sp_key_from_bytes(p, len)       a key over caller bytes (borrowed)
 *   sp_key_lt/le/eq/cmp             total order (reads bytes only as said above)
 *   sp_key_len, sp_key_ptr          length; the bytes (NULL when len <= 8: use sp_key_bytes)
 *   sp_key_head(k, off)             bytes [off, off + 8), big-endian, zero past the end
 *   sp_key_bytes(k, off, buf, n)    copies up to n bytes from off; returns how many
 *   sp_key_hash(k)                  a hash of every byte (fingerprints); h * C for an 8-byte key
 *   sp_key_cpl(a, b)                the length of the common prefix (reads bytes when the heads are equal)
 *   sp_key_prefix(k, n)             the first n bytes of k (n <= length; borrows k's bytes)
 *   sp_key_rd / sp_key_wr           a key field shared with lock-free readers (two words, the pointer published: a
 *                                   reader may see a torn key, which version validation discards)
 *
 * For the hint layer (models never see more than this):
 *   sp_key_proj(k)            sp_key_head(k, 0): order-preserving, lossy in general. Only performance
 *                             depends on it, never correctness (hint.h "valid start" lemma).
 *   sp_key_proj_at(k, off)    sp_key_head(k, off): for a model that has learned its keys share off bytes
 *   sp_key_proj_exact(k, off) whether that projection is all of k past off (k ends by off + 8): then every
 *                             key with that projection or more is >= k; otherwise only those with more are
 *   sp_key_from_proj(p, off)  an 8-byte key with head p at off 0 (off > 0: the smallest key), to search by projection
 * Persistent model state holds projections or copies of key bytes, never key handles (a handle points
 * into memory the tree may free).
 */
#ifndef SP_KEY_H
#define SP_KEY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "base/config.h"

typedef struct {
    uint64_t h;
    uint64_t pl;
} sp_key_t;

#define SP_KEY_MAX_LEN 255u
#define SP_KEY_PINF_   ((uint64_t)1 << 55)
#define SP_KEY_PTR_    (SP_KEY_PINF_ - 1)

#define SP_KEY_MIN ((sp_key_t){0, 0})
#define SP_KEY_MAX ((sp_key_t){~(uint64_t)0, SP_KEY_PINF_})

static inline size_t         sp_key_len(sp_key_t k)  { return (size_t)(k.pl >> 56); }
static inline const uint8_t *sp_key_ptr(sp_key_t k)  { return (const uint8_t *)(uintptr_t)(k.pl & SP_KEY_PTR_); }
static inline int            sp_key_pinf(sp_key_t k) { return (k.pl & SP_KEY_PINF_) != 0; }

static inline sp_key_t sp_key_from_u64(uint64_t x) { return (sp_key_t){x, (uint64_t)8 << 56}; }
static inline uint64_t sp_key_u64(sp_key_t k)      { return k.h; }

/* the 8 bytes at p (n of them, n <= 8), big-endian, zero-padded */
static inline uint64_t sp_load_be_(const uint8_t *p, size_t n)
{
    uint64_t x = 0;
    if (n >= 8) {
        memcpy(&x, p, 8);
        return __builtin_bswap64(x);
    }
    for (size_t i = 0; i < n; i++) x |= (uint64_t)p[i] << (56 - 8 * i);
    return x;
}

static inline sp_key_t sp_key_from_bytes(const void *p, size_t len)
{
    const uint8_t *b = p;
    return (sp_key_t){sp_load_be_(b, len < 8 ? len : 8), (len > 8 ? (uint64_t)(uintptr_t)b : 0) | (uint64_t)len << 56};
}

/* a user key: 1..SP_KEY_MAX_LEN bytes, and a pointer that leaves the flag bits free */
static inline int sp_key_valid(sp_key_t k)
{
    return !sp_key_pinf(k) && sp_key_len(k) >= 1;
}
static inline int sp_key_ptr_ok(const void *p) { return ((uintptr_t)p >> 55) == 0; }

/* the bytes after the heads (both keys longer than 8, equal heads): out of line, so the hot paths stay small */
static __attribute__((noinline, cold)) int sp_key_cmp_rest_(sp_key_t a, sp_key_t b)
{
    size_t len_a = sp_key_len(a), len_b = sp_key_len(b), rest = (len_a < len_b ? len_a : len_b) - 8;
    int    cmp   = memcmp(sp_key_ptr(a) + 8, sp_key_ptr(b) + 8, rest);
    if (cmp) return cmp < 0 ? -1 : 1;
    return len_a < len_b ? -1 : len_a > len_b;
}

/* the order when the heads are equal */
static inline int sp_key_cmp_tie_(sp_key_t a, sp_key_t b)
{
    if (__builtin_expect(((a.pl | b.pl) & SP_KEY_PINF_) != 0, 0)) return sp_key_pinf(a) - sp_key_pinf(b);
    size_t len_a = sp_key_len(a), len_b = sp_key_len(b);
    if (__builtin_expect(len_a > 8 && len_b > 8, 0)) return sp_key_cmp_rest_(a, b);
    return len_a < len_b ? -1 : len_a > len_b;   /* equal heads: the shorter is a prefix of the longer */
}

/* comparing a and b reads key bytes (equal heads, both longer than 8): only after the node is validated */
static inline int sp_key_cmp_needs_bytes(sp_key_t a, sp_key_t b)
{
    return a.h == b.h && sp_key_len(a) > 8 && sp_key_len(b) > 8 && !sp_key_pinf(a) && !sp_key_pinf(b);
}

static inline int sp_key_cmp(sp_key_t a, sp_key_t b)
{
    if (a.h != b.h) return a.h < b.h ? -1 : 1;
    return sp_key_cmp_tie_(a, b);
}
static inline int sp_key_lt(sp_key_t a, sp_key_t b) { return a.h != b.h ? a.h < b.h : sp_key_cmp_tie_(a, b) < 0; }
static inline int sp_key_le(sp_key_t a, sp_key_t b) { return a.h != b.h ? a.h < b.h : sp_key_cmp_tie_(a, b) <= 0; }
static inline int sp_key_eq(sp_key_t a, sp_key_t b) { return a.h == b.h && sp_key_cmp_tie_(a, b) == 0; }

static inline uint64_t sp_key_head(sp_key_t k, size_t off)
{
    if (off == 0) return k.h;
    size_t len = sp_key_len(k);
    if (off >= len) return 0;
    if (len <= 8) return k.h << (8 * off);
    size_t n = len - off;
    return sp_load_be_(sp_key_ptr(k) + off, n < 8 ? n : 8);
}

static inline size_t sp_key_bytes(sp_key_t k, size_t off, void *buf, size_t n)
{
    size_t len = sp_key_len(k);
    if (off >= len) return 0;
    if (n > len - off) n = len - off;
    if (len > 8) {
        memcpy(buf, sp_key_ptr(k) + off, n);
    } else {
        uint8_t *b = buf;
        for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(k.h >> (56 - 8 * (off + i)));
    }
    return n;
}

/* the hash of the bytes after the head (keys longer than 8): out of line */
static __attribute__((noinline, cold)) uint64_t sp_key_hash_rest_(sp_key_t k, uint64_t x)
{
    const uint8_t *bytes = sp_key_ptr(k);
    size_t         len   = sp_key_len(k);
    for (size_t off = 8; off < len; off += 8) {        /* 8 bytes at a time, mixed by the golden-ratio multiply */
        size_t n = len - off;
        x = (x ^ sp_load_be_(bytes + off, n < 8 ? n : 8)) * 0x9E3779B97F4A7C15ull;
    }
    return x ^ len;
}

static inline uint64_t sp_key_hash(sp_key_t k)
{
    uint64_t x = k.h * 0x9E3779B97F4A7C15ull;
    if (__builtin_expect(sp_key_len(k) > 8, 0)) x = sp_key_hash_rest_(k, x);
    return x;
}

static inline size_t sp_key_cpl(sp_key_t a, sp_key_t b)
{
    size_t len_a = sp_key_len(a), len_b = sp_key_len(b), shorter = len_a < len_b ? len_a : len_b;
    uint64_t diff = a.h ^ b.h;
    if (diff) {                                  /* the first differing byte is in the heads */
        size_t common = (size_t)__builtin_clzll(diff) / 8;   /* leading zero bytes of the xor: bytes that agree */
        return common < shorter ? common : shorter;
    }
    if (shorter <= 8) return shorter;
    const uint8_t *bytes_a = sp_key_ptr(a), *bytes_b = sp_key_ptr(b);
    size_t i = 8;
    while (i < shorter && bytes_a[i] == bytes_b[i]) i++;
    return i;
}

static inline sp_key_t sp_key_prefix(sp_key_t k, size_t n)
{
    uint64_t head = n >= 8 ? k.h : n ? k.h & (~(uint64_t)0 << (64 - 8 * n)) : 0;   /* the head's first n bytes */
    return (sp_key_t){head, (n > 8 ? k.pl & SP_KEY_PTR_ : 0) | (uint64_t)n << 56};
}

/*
 * The word with the pointer is stored with release and loaded with acquire: a reader that sees a new copy's
 * pointer sees the bytes written into it before (tree/keys.h, key_own). Version validation cannot give
 * that: a reader may compare the bytes before it validates. (x86: plain moves either way.)
 */
#define sp_key_rd(f) ((sp_key_t){__atomic_load_n(&(f).h, __ATOMIC_RELAXED), __atomic_load_n(&(f).pl, __ATOMIC_ACQUIRE)})
#define sp_key_wr(f, k)                                                   \
    do {                                                                  \
        sp_key_t sp_kw_ = (k);                                            \
        __atomic_store_n(&(f).h, sp_kw_.h, __ATOMIC_RELAXED);             \
        __atomic_store_n(&(f).pl, sp_kw_.pl, __ATOMIC_RELEASE);           \
    } while (0)

static inline uint64_t sp_key_proj(sp_key_t k)                 { return sp_key_head(k, 0); }
static inline uint64_t sp_key_proj_at(sp_key_t k, size_t off)  { return sp_key_head(k, off); }
static inline int      sp_key_proj_exact(sp_key_t k, size_t off) { return sp_key_len(k) <= off + 8; }
static inline sp_key_t sp_key_from_proj(uint64_t p, size_t off) { return off ? SP_KEY_MIN : sp_key_from_u64(p); }

#endif
