/*
 * tab.h -- a table of the hierarchy, the lens it projects keys with, and the landing down the tables:
 * everything a reader touches (zloc.h has the design).
 *
 * Lens. A table works on 64-bit projections of the keys, and a projection that starts at the first key
 * byte says nothing when the keys share a long prefix (URLs, paths, composite keys: every key would land in
 * one bucket). So the hierarchy projects from an offset:
 *
 *     smallest key   h t t p s : / / e x . c o m / i t e m / 0 0 0 1
 *     largest key    h t t p s : / / e x . c o m / i t e m / 9 9 9 9
 *                    |<------- common prefix: 20 bytes ------->|
 *                    |<------ offset: 16 bytes ------->|<---->|        SP_ZLOC_LENS_ROOM = 4 bytes kept
 *     projection of  ...//ex.com/item/5000  =  the 8 bytes from the offset: "tem/5000"
 *
 * A whole-tree fit reads the smallest and the largest key (the first and the last leaf that hold keys),
 * takes their common prefix, and keeps SP_ZLOC_LENS_ROOM of its bytes in the projection, as room for keys
 * that come later beyond either end. Every key between those two shares the prefix up to the offset, and
 * projects to the 8 bytes after it (sp_key_proj_at); a key below the prefix projects to 0, one above to
 * UINT64_MAX, so the projection stays monotone over all keys (lossy, as always: only speed depends on it).
 * The offset and the prefix (as projections: models hold no keys) live behind the top table's entries
 * and are copied with it; offset 0 is the plain sp_key_proj. When keys outside the prefix are in the tree
 * (feedback sees them in the leaf it reached), the whole tree is fitted again.
 *
 * Deeper lenses. One offset for the whole hierarchy is not enough when the keys share prefixes of every
 * length (URLs: a host, then its paths): the leaves of one site may share 30 bytes, and 8 bytes past
 * the tree's common prefix tell none of them apart. So a sub-table may have a lens of its own: when a
 * bucket is fitted (deepen, refit) and its leaves start with keys longer than the projection, the table
 * projects from their common prefix instead (fit.c). Its lens follows its entries like the top table's,
 * holds every byte before its offset, and the landing checks the key against it: a key below the prefix
 * takes `below`, one above it the last bucket. Its own sub-tables project as it does. 8-byte keys never
 * get one (their projections are all of them).
 */
#ifndef SP_HINT_ZLOC_TAB_H
#define SP_HINT_ZLOC_TAB_H

#include "hint/entry.h"
#include "hint/types.h"

typedef struct zloc_tab {
    uint64_t base;          /* projected key where the first bucket starts */
    uint64_t nbuckets;
    uint64_t below;         /* sub-tables: the entry for keys below base (a leaf, never a pointer) */
    unsigned shift;         /* every bucket is 2^shift projected keys wide */
    uint16_t depth;         /* 0 for the top table */
    uint16_t unit;          /* hent_unit_shift(shift): the unit of an entry's next_at */
    uint32_t bad_landings;  /* sampled bad landings since the table was built (a racy counter: hints only) */
    uint32_t lens_off;      /* the top table: its lens' offset (0: plain projections). A sub-table: 0 if it projects
                               as its parent does, else the offset of a lens of its own ("Deeper lenses", above) */
    uint64_t entry[];       /* nbuckets entries (hint/entry.h), relaxed atomic words; the lens, if any, follows */
} zloc_tab_t;

/* how a hierarchy projects keys (Lens, above): from byte `offset` on; `prefix` holds bytes [0, offset) */
#define ZLOC_PREFIX_WORDS ((SP_KEY_MAX_LEN + 7) / 8)
typedef struct {
    uint32_t offset;
    uint32_t spare;
    uint64_t prefix[ZLOC_PREFIX_WORDS];   /* big-endian words; the last one is cut at the offset */
} zloc_lens_t;

static inline const zloc_lens_t *zloc_lens(const zloc_tab_t *top) { return (const zloc_lens_t *)&top->entry[top->nbuckets]; }

/* the projected key where bucket `bucket` of tab starts */
static inline uint64_t zloc_bucket_start(const zloc_tab_t *tab, uint64_t bucket) { return tab->base + (bucket << tab->shift); }

/* the projection of key under the lens; *side: -1 the key is below the prefix, 1 above it, 0 it shares it */
static inline uint64_t zloc_proj_side(const zloc_lens_t *lens, sp_key_t key, int *side)
{
    uint32_t offset = lens->offset;
    *side = 0;
    if (!offset) return sp_key_proj(key);
    /* compare the key with the prefix 8 bytes at a time; the last word only up to the offset */
    for (uint32_t i = 0; i < offset / 8 + (offset % 8 != 0); i++) {
        int      whole = 8 * (i + 1) <= offset;
        uint64_t mask  = whole ? ~(uint64_t)0 : ~(uint64_t)0 << (64 - 8 * (offset % 8));   /* the bytes before the offset */
        uint64_t word  = sp_key_proj_at(key, 8 * i) & mask;
        if (word != lens->prefix[i]) {                       /* outside the prefix: it decides the order */
            *side = word < lens->prefix[i] ? -1 : 1;
            return word < lens->prefix[i] ? 0 : UINT64_MAX;
        }
    }
    return sp_key_proj_at(key, offset);
}
static inline uint64_t zloc_proj_lens(const zloc_lens_t *lens, sp_key_t key) { int side; return zloc_proj_side(lens, key, &side); }

/* out of line: inlined into hint_zloc_land, the lens loop alone cost 6% of a get on 8-byte keys */
static __attribute__((noinline, cold)) uint64_t zloc_proj_through_lens_(const zloc_tab_t *top, sp_key_t key)
{
    return zloc_proj_lens(zloc_lens(top), key);
}

/* the projection of key in the hierarchy under top table `top` */
static inline uint64_t zloc_proj(const zloc_tab_t *top, sp_key_t key)
{
    return __builtin_expect(!top->lens_off, 1) ? sp_key_proj(key) : zloc_proj_through_lens_(top, key);
}

/*
 * Where a leaf starts, as a projection: the least projection whose keys are all >= the leaf's lo. That is
 * lo's projection when it is all of lo (sp_key_proj_exact: every 8-byte key), else one more: a key with
 * the same projection as a longer lo may be below it. Every entry is made from these, so a leaf it names
 * starts at or below the keys it serves (hint/entry.h), whatever the keys' lengths.
 */
static inline uint64_t zloc_start_lens(const zloc_lens_t *lens, sp_key_t lo)
{
    int      side;
    uint64_t p = zloc_proj_side(lens, lo, &side);
    int      exact = !side && sp_key_proj_exact(lo, lens->offset);
    return p + (!exact && p != UINT64_MAX);
}

/* the lens table tab projects with: its own (the top table, a deeper lens), else the one it was reached with */
static inline const zloc_lens_t *zloc_tab_lens(const zloc_tab_t *tab, const zloc_lens_t *parent)
{
    return !tab->depth || tab->lens_off ? zloc_lens(tab) : parent;
}

static node_t *zloc_land_deeper_(const zloc_tab_t *sub, sp_key_t key);

/*
 * The landing (hint_zloc_land): down the tables from tab to the leaf-pair entry for projected key
 * key_proj, and the leaf it picks. NULL outside the top table. A sub-table with a lens of its own
 * projects the key again (out of line, zloc_land_deeper_).
 *
 *     top table      | b0 | b1 | b2 | b3 | ...          bucket = (key_proj - base) >> shift
 *                                 |
 *                                 v  sub-table pointer
 *     sub-table      | below | c0 | c1 | c2 |           below base: `below`; above its last bucket: the last
 *                                       |
 *                                       v  leaf pair: hent_pick
 *                                     leaf
 */
static inline __attribute__((always_inline)) node_t *zloc_land_in(const zloc_tab_t *tab, uint64_t off, uint64_t bucket,
                                                                  uint64_t key_proj, sp_key_t key)
{
    for (;;) {
        HINT_TOUCH(&tab->entry[bucket]);
        uint64_t entry = SP_RD_ACQ(tab->entry[bucket]);     /* acquire: a sub-table's contents were published by the CAS */
        if (__builtin_expect(!hent_is_sub(entry), 1))      /* off's low shift bits: the offset into the bucket */
            return node_from_index(hent_pick(entry, (off & (((uint64_t)1 << tab->shift) - 1)) >> tab->unit));
        const zloc_tab_t *sub = hent_sub_ptr(entry);
        HINT_COUNT_LOAD();
        HINT_TOUCH(sub);
        if (__builtin_expect(sub->lens_off != 0, 0)) return zloc_land_deeper_(sub, key);
        if (key_proj < sub->base) return node_from_index(hent_leaf(SP_RD(sub->below)));
        tab = sub;
        off = key_proj - tab->base;
        bucket = off >> tab->shift;
        if (bucket >= tab->nbuckets) {                      /* above the fitted range: the last bucket's end */
            bucket = tab->nbuckets - 1;
            off    = (bucket << tab->shift) | (((uint64_t)1 << tab->shift) - 1);
        }
    }
}

static inline __attribute__((always_inline)) node_t *zloc_land_at(const zloc_tab_t *tab, uint64_t key_proj, sp_key_t key)
{
    if (key_proj < tab->base) return NULL;
    uint64_t off    = key_proj - tab->base;                 /* from the table's base */
    uint64_t bucket = off >> tab->shift;
    if (bucket >= tab->nbuckets) return NULL;
    return zloc_land_in(tab, off, bucket, key_proj, key);
}

/* into a sub-table with a lens of its own: the key projected again, or `below` / the last bucket outside its prefix */
static __attribute__((noinline, cold)) node_t *zloc_land_deeper_(const zloc_tab_t *sub, sp_key_t key)
{
    int      side;
    uint64_t key_proj = zloc_proj_side(zloc_lens(sub), key, &side);
    if (side < 0 || (!side && key_proj < sub->base)) return node_from_index(hent_leaf(SP_RD(sub->below)));
    uint64_t off = key_proj - sub->base, bucket = off >> sub->shift;
    if (side > 0 || bucket >= sub->nbuckets) {
        bucket = sub->nbuckets - 1;
        off    = (bucket << sub->shift) | (((uint64_t)1 << sub->shift) - 1);
    }
    return zloc_land_in(sub, off, bucket, key_proj, key);
}

/* a hierarchy with a lens: the whole landing out of line, so that the common one has no call in it (a call
   on a cold branch inside the inlined landing still cost 3% of a get on 8-byte keys) */
static __attribute__((noinline, cold)) node_t *zloc_land_through_lens_(const zloc_tab_t *tab, sp_key_t key)
{
    return zloc_land_at(tab, zloc_proj_lens(zloc_lens(tab), key), key);
}

#endif
