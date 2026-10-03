/*
 * tags.h -- a leaf's tags (part of node.h: include that).
 *
 * Tags: tags[i] = sp_tag(key i) for i < num, a 1-byte hash of the whole key, kept in
 * step with the heads by every mutation below. node_leaf_find_opt compares a key's tag with all of them
 * at once and checks only the entries whose tag matches. The tags are stored and loaded as whole uint64
 * words (relaxed atomics, like every other shared word), so readers race with nothing. Heads and values,
 * keys and children are separate arrays so a search touches only heads / keys.
 *
 */
#ifndef SP_NODE_TAGS_H
#define SP_NODE_TAGS_H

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
 * The tag updates below move the tag bytes with memmove (layout.h, SP_SHIFT_BYTES); under tsan they shift
 * them inside whole words (byte i of the tags is byte i % 8 of word i / 8), reading each word once and
 * storing it once. Writers only (the node is locked or private).
 */

/* open tag position p among m tags and put t there */
static inline void node_tags_insert(node_t *n, unsigned hw, uint32_t p, uint32_t m, uint8_t t)
{
    uint64_t *w = node_tags(n, hw);
    if (SP_SHIFT_BYTES) {
        uint8_t *b = (uint8_t *)w;
        if (p < m) memmove(b + p + 1, b + p, m - p);
        b[p] = t;
        return;
    }
    uint32_t  a = p / 8, z = m / 8;                         /* words a..z change */
    for (uint32_t i = z; i > a; i--) SP_WR(w[i], SP_RD(w[i]) << 8 | SP_RD(w[i - 1]) >> 56);
    uint64_t  x = SP_RD(w[a]), lo = ((uint64_t)1 << (8 * (p % 8))) - 1;
    SP_WR(w[a], (x & lo) | (uint64_t)t << (8 * (p % 8)) | (x & ~lo) << 8);
}

/* close tag position p among m tags */
static inline void node_tags_remove(node_t *n, unsigned hw, uint32_t p, uint32_t m)
{
    uint64_t *w = node_tags(n, hw);
    if (SP_SHIFT_BYTES) {
        uint8_t *b = (uint8_t *)w;
        memmove(b + p, b + p + 1, m - p - 1);
        b[m - 1] = 0;                                       /* as the word shift leaves it */
        return;
    }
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
