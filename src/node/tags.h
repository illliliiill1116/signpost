/*
 * tags.h -- a leaf's tags (part of node.h: include that).
 *
 * Tags: tags[i] = sp_tag(key i) for i < num, a 1-byte hash of the whole key, kept in
 * step with the heads by every mutation below. node_leaf_find_opt compares a key's tag with all of them
 * at once and checks only the entries whose tag matches. The tags are stored and loaded as whole uint64
 * words (relaxed atomics, like every other shared word), so readers race with nothing. Heads and values,
 * keys and children are separate arrays so a search touches only heads / keys.
 *
 *     word 0                                  word 1
 *     | t0 t1 t2 t3 t4 t5 t6 t7 |             | t8 t9 ...
 *       byte i of the tags is byte i % 8 of word i / 8 (little-endian: tag 0 is the low byte)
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
 * them inside whole words, reading each word once and storing it once. Writers only (the node is locked
 * or private). `width` is the leaf's head width (the tags' place does not depend on it today).
 */

/*
 * Open tag position pos among count tags and put tag there.
 *
 *     words   first .................. last          (the words that change)
 *     before  | a b c d e f g h | i j ...
 *     after   | a b c T d e f g | h i j ...         pos = 3: bytes from pos on move up one,
 *                                                   each word's top byte into the next word's bottom
 */
static inline void node_tags_insert(node_t *n, unsigned width, uint32_t pos, uint32_t count, uint8_t tag)
{
    uint64_t *words = node_tags(n, width);
    if (SP_SHIFT_BYTES) {
        uint8_t *bytes = (uint8_t *)words;
        if (pos < count) memmove(bytes + pos + 1, bytes + pos, count - pos);
        bytes[pos] = tag;
        return;
    }
    uint32_t first = pos / 8, last = count / 8;
    for (uint32_t i = last; i > first; i--)                /* whole words above: up one byte, the carry from below */
        SP_WR(words[i], SP_RD(words[i]) << 8 | SP_RD(words[i - 1]) >> 56);
    uint64_t word  = SP_RD(words[first]);
    uint64_t below = ((uint64_t)1 << (8 * (pos % 8))) - 1; /* the bytes before pos stay */
    SP_WR(words[first], (word & below) | (uint64_t)tag << (8 * (pos % 8)) | (word & ~below) << 8);
}

/*
 * Close tag position pos among count tags.
 *
 *     before  | a b c d e f g h | i j ...
 *     after   | a b c e f g h i | j ... 0           pos = 3: bytes after pos move down one,
 *                                                   each word's bottom byte into the previous word's top
 */
static inline void node_tags_remove(node_t *n, unsigned width, uint32_t pos, uint32_t count)
{
    uint64_t *words = node_tags(n, width);
    if (SP_SHIFT_BYTES) {
        uint8_t *bytes = (uint8_t *)words;
        memmove(bytes + pos, bytes + pos + 1, count - pos - 1);
        bytes[count - 1] = 0;                               /* as the word shift leaves it */
        return;
    }
    uint32_t first = pos / 8, last = (count - 1) / 8;
    uint64_t word  = SP_RD(words[first]);
    uint64_t below = ((uint64_t)1 << (8 * (pos % 8))) - 1;  /* the bytes before pos stay */
    uint64_t carry = first < last ? SP_RD(words[first + 1]) : 0;
    SP_WR(words[first], (word & below) | ((word >> 8) & ~below) | carry << 56);
    for (uint32_t i = first + 1; i <= last; i++)           /* whole words above: down one byte, the carry from above */
        SP_WR(words[i], SP_RD(words[i]) >> 8 | (i < last ? SP_RD(words[i + 1]) << 56 : 0));
}

/* tag count - 1 takes the place of tag pos, and its own place is cleared (one or two words, each stored once) */
static inline void node_tags_move_last(node_t *n, unsigned width, uint32_t pos, uint32_t count)
{
    uint64_t *words = node_tags(n, width);
    uint32_t  last  = count - 1;
    uint64_t  tag   = (SP_RD(words[last / 8]) >> (8 * (last % 8))) & 0xFF;
    uint64_t  word  = SP_RD(words[last / 8]) & ~((uint64_t)0xFF << (8 * (last % 8)));
    if (pos / 8 != last / 8) {
        SP_WR(words[last / 8], word);
        word = SP_RD(words[pos / 8]);
    }
    if (pos != last) word = (word & ~((uint64_t)0xFF << (8 * (pos % 8)))) | tag << (8 * (pos % 8));
    SP_WR(words[pos / 8], word);
}

/* the tags of a leaf become tags[0, count): whole words, the last one filled with zeros */
static inline void node_tags_set(node_t *n, unsigned width, const uint8_t *tags, uint32_t count)
{
    uint64_t *words = node_tags(n, width);
    for (uint32_t w = 0; w * 8 < count; w++) {
        uint64_t word = 0;
        for (uint32_t b = 0; b < 8 && w * 8 + b < count; b++) word |= (uint64_t)tags[w * 8 + b] << (8 * b);
        SP_WR(words[w], word);
    }
}

/* tags [from, from + count) of src become tags [0, count) of dst: whole words, each one or two words of src shifted */
static inline void node_tags_copy(node_t *dst, const node_t *src, unsigned width, uint32_t from, uint32_t count)
{
    const uint64_t *src_words = node_tags((node_t *)src, width);
    uint64_t       *dst_words = node_tags(dst, width);
    uint32_t        first = from / 8, bit_off = 8 * (from % 8);   /* where tag `from` sits */
    for (uint32_t j = 0; j * 8 < count; j++) {
        uint64_t word = SP_RD(src_words[first + j]) >> bit_off;
        if (bit_off && first + j + 1 < SP_LEAF_TAGB(width) / 8) word |= SP_RD(src_words[first + j + 1]) << (64 - bit_off);
        SP_WR(dst_words[j], word);
    }
}

#endif
