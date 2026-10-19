/* lens.c -- the lens of a whole-tree fit (tab.h), and keys made back from projections under a lens */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/*
 * The lens' prefix, then proj's 8 bytes (big-endian), cut at the longest key; with `trim`, proj's zero bytes
 * at its end dropped first. In buf; returns the length.
 */
static size_t lens_bytes(const zloc_lens_t *lens, uint64_t proj, int trim, uint8_t buf[SP_KEY_MAX_LEN])
{
    size_t len = lens->offset, used = 8;
    for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)(lens->prefix[i / 8] >> (56 - 8 * (i % 8)));
    if (trim) while (used && !(uint8_t)(proj >> (64 - 8 * used))) used--;
    if (len + used > SP_KEY_MAX_LEN) used = SP_KEY_MAX_LEN - len;
    for (size_t i = 0; i < used; i++) buf[len + i] = (uint8_t)(proj >> (56 - 8 * i));
    return len + used;
}

sp_key_t zloc_lens_key(const zloc_lens_t *lens, uint64_t proj, uint8_t buf[SP_KEY_MAX_LEN])
{
    if (!lens->offset) return sp_key_from_proj(proj, 0);
    return sp_key_from_bytes(buf, lens_bytes(lens, proj, 0, buf));
}

sp_key_t zloc_lens_bucket_key(const zloc_lens_t *lens, uint64_t start, uint8_t buf[SP_KEY_MAX_LEN])
{
    return sp_key_from_bytes(buf, lens_bytes(lens, start, 1, buf));
}

int zloc_lens_eq(const zloc_lens_t *a, const zloc_lens_t *b)
{
    return a->offset == b->offset && !memcmp(a->prefix, b->prefix, sizeof a->prefix);
}

/*
 * The lens of a whole-tree fit: the common prefix of the smallest and the largest key, less
 * SP_ZLOC_LENS_ROOM bytes. They are read in one go (a key read from a record is only good during this
 * operation). Anything odd (empty leaves at either end, a node being written) gives offset 0.
 */
void zloc_lens_probe(struct sp *t, zloc_lens_t *lens)
{
    memset(lens, 0, sizeof *lens);
    if (!ZLOC_ON(LENS)) return;                              /* (ablation: no lens) */
    hint_node_t first_leaf, last_leaf;
    node_t *n = sp_node_cover(t, SP_KEY_MIN, 0);
    for (unsigned hops = 0;; hops++, n = first_leaf.next) { /* the first leaf that holds keys */
        if (hops == 64 || !n || !sp_node_read(t, n, &first_leaf) || first_leaf.level) return;
        if (first_leaf.num) break;
    }
    uint8_t lo_bytes[SP_KEY_MAX_LEN], hi_bytes[SP_KEY_MAX_LEN];
    memset(hi_bytes, 0xFF, sizeof hi_bytes);
    n = sp_node_cover(t, sp_key_from_bytes(hi_bytes, SP_KEY_MAX_LEN), 0);   /* the last leaf: it covers the largest possible key */
    if (!n || !sp_node_read(t, n, &last_leaf) || last_leaf.level || !last_leaf.num) return;
    size_t lo_len = sp_key_bytes(first_leaf.first, 0, lo_bytes, sizeof lo_bytes);
    size_t hi_len = sp_key_bytes(last_leaf.last, 0, hi_bytes, sizeof hi_bytes);
    size_t common = 0;
    while (common < lo_len && common < hi_len && lo_bytes[common] == hi_bytes[common]) common++;
    if (common <= SP_ZLOC_LENS_ROOM) return;
    lens->offset = (uint32_t)(common - SP_ZLOC_LENS_ROOM);
    for (size_t i = 0; i < lens->offset; i++)               /* the prefix as big-endian words */
        lens->prefix[i / 8] |= (uint64_t)lo_bytes[i] << (56 - 8 * (i % 8));
}
