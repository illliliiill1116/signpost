/*
 * layout.h -- where everything in a node is (part of node.h: include that).
 *
 * Memory layout (SP_NODE_SIZE bytes):
 *
 *     leaf:      [ header | tags[cap] (pad to 8) | heads[cap] (w bytes each) | vals[cap] ]
 *     internal:  [ header | sum[SP_ISUM] (pad to a line) | heads[SP_ICAP] | pls[SP_ICAP] | kids[SP_ICAP] ]
 *
 * An internal node keeps its separators as two arrays, the words of each sp_key_t apart (heads: the
 * first 8 bytes, pls: length and pointer), so a search reads 8 bytes per separator, 8 to a line. sum[j]
 * is heads[8j], the first head of each line: a search compares the key with sum, which shares the
 * header's lines, then with the one line of heads that sum picks (search.h, node_route_opt).
 *
 *     sum      | h0  h8  h16 h24 ... |                           key's head between h16 and h24:
 *     heads    | h0 .. h7 | h8 .. h15 | h16 .. h23 | h24 ...     only the line h16 .. h23 is read
 *
 * A leaf's head width w is the tree's: 8 bytes for a tree of 8-byte keys (its heads are its keys), and
 * SP_REC_W = 4 for a tree with key_of (docs/leaf.md P3: past the prefix, fewer bytes tell keys apart, and
 * the records settle ties; 2 bytes halved the load), so cap is SP_CAP or SP_CAP_REC. Every leaf function takes the tree's kf, and
 * w = SP_LW(kf) is a constant once a caller's kf is (the fast paths are compiled for each). The tags come
 * first, in the cache line the header shares (a get reads the header anyway): values first instead cost a
 * get on 8-byte keys 7%.
 */
#ifndef SP_NODE_LAYOUT_H
#define SP_NODE_LAYOUT_H

/* the head of key in a leaf whose prefix length is p: the key's bytes from p on */
static inline uint64_t node_head_at(sp_key_t key, unsigned p) { return p ? sp_key_head(key, p) : key.h; }
/* the same, w bytes wide (the head a leaf with w-byte heads stores) */
static inline uint64_t node_hkey(sp_key_t key, unsigned p, unsigned w)
{
    uint64_t h = node_head_at(key, p);
    return w == 8 ? h : h >> (64 - 8 * w);
}
/*
 * Entries per node. A leaf with w-byte heads: the tags (padded to 8), the heads, the values (from the next
 * multiple of 8): up to 7 bytes are set aside for each padding.
 */
#define SP_HDR      offsetof(node_t, body)
#define SP_LEAF_CAP(w)       ((SP_NODE_SIZE - SP_HDR - 14) / ((w) + sizeof(slot_t) + 1))
#define SP_LEAF_TAGB(w)      ((SP_LEAF_CAP(w) + 7) & ~(size_t)7)                   /* bytes of tags, from body */
#define SP_LEAF_HEADS_OFF(w) SP_LEAF_TAGB(w)                                       /* from body */
#define SP_LEAF_VALS_OFF(w)  ((SP_LEAF_HEADS_OFF(w) + SP_LEAF_CAP(w) * (w) + 7) & ~(size_t)7)
#define SP_REC_W    4                                      /* head width of a tree with key_of */
#define SP_LW(kf)   ((kf) ? (unsigned)SP_REC_W : 8u)        /* the head width of a tree, from its kf */
#define SP_CAP      SP_LEAF_CAP(8)                         /* a leaf of 8-byte keys */
#define SP_CAP_REC  SP_LEAF_CAP(SP_REC_W)                  /* a leaf of a tree with key_of */
/* internal: sum first (at most SP_ISUM words), the heads from the next line, then the pls and the kids */
#define SP_IBLK     8                                      /* heads per line: one sum entry each */
#define SP_ISUM     (((SP_NODE_SIZE - SP_HDR) / (2 * sizeof(uint64_t) + sizeof(slot_t)) + SP_IBLK - 1) / SP_IBLK)
#define SP_IHEADS_OFF (((SP_HDR + SP_ISUM * sizeof(uint64_t) + 63) & ~(size_t)63) - SP_HDR)   /* from body */
#define SP_ICAP     ((SP_NODE_SIZE - SP_HDR - SP_IHEADS_OFF) / (2 * sizeof(uint64_t) + sizeof(slot_t)))
#define SP_IPLS_OFF (SP_IHEADS_OFF + SP_ICAP * sizeof(uint64_t))
#define SP_MIN_(a, b) ((a) < (b) ? (a) : (b))
#define SP_MAX_(a, b) ((a) > (b) ? (a) : (b))
#define SP_CAP_MAX  SP_MAX_(SP_CAP, SP_CAP_REC)                    /* the most entries a leaf can hold */
#define SP_MINCAP   SP_MIN_(SP_MIN_(SP_CAP, SP_CAP_REC), SP_ICAP)  /* the fewest any node can */
#define SP_KIDS_OFF  (SP_IPLS_OFF + SP_ICAP * sizeof(uint64_t))              /* internal, from body */

/*
 * Upper bound on tree height, derived, never configured.
 *
 * A node splits at its median, so both halves hold >= CAP/2 entries, and a
 * new level appears only when a root that is full splits. (The last node of a
 * level may split 90/10, tree/put.c split_point: then the new last node is the
 * small one, and every node off the right edge, the first child's whole subtree
 * among them, still holds >= CAP/2.)
 * Nodes are named by SP_ARENA_BITS-bit indices, so at most 2^SP_ARENA_BITS of
 * them exist. Even with fanout SP_MINCAP/2, height h needs (SP_MINCAP/2)^(h-1)
 * nodes; the +2 is slack for the sentinel path and rounding. Growth code still
 * checks this at run time (fail fast rather than overflow the descent arrays).
 */
#define SP_MIN_FANOUT_LOG2 (31 - __builtin_clz((unsigned)(SP_MINCAP / 2)))
#define SP_MAX_HEIGHT      (SP_ARENA_BITS / SP_MIN_FANOUT_LOG2 + 2)

_Static_assert(SP_HDR % 8 == 0, "body must be 8-byte aligned");
_Static_assert(sizeof(node_t) == SP_HDR, "body must be the last member");
_Static_assert(SP_HDR + SP_LEAF_VALS_OFF(8) + SP_CAP * sizeof(slot_t) <= SP_NODE_SIZE, "leaf entries overflow the node");
_Static_assert(SP_HDR + SP_LEAF_VALS_OFF(SP_REC_W) + SP_CAP_REC * sizeof(slot_t) <= SP_NODE_SIZE, "leaf entries overflow the node");
_Static_assert(SP_HDR + SP_KIDS_OFF + SP_ICAP * sizeof(slot_t) <= SP_NODE_SIZE, "internal entries overflow the node");
_Static_assert(SP_ISUM * SP_IBLK >= SP_ICAP, "internal: a sum entry for every line of heads");
_Static_assert(SP_IBLK == 8, "internal: a search compares one line of heads, 8 words, at once (search.h)");
_Static_assert(SP_MINCAP >= 8, "SP_NODE_SIZE too small: splits need room");
_Static_assert(SP_CAP_MAX < ((uint32_t)1 << 16), "node.num / positions assume < 64K entries");
_Static_assert(SP_MAX_HEIGHT >= 2 && SP_MAX_HEIGHT <= 16, "SP_MAX_HEIGHT out of range");

/*
 * A leaf's heads, values and tags move as bytes (memmove: wide stores) except under tsan. A store per entry was
 * a hundred stores per insert, more than the store buffer holds, and the next locked instruction waited
 * for them all. Lock-free readers may see a head or value half moved: like the vector loads of the tags
 * (search.h), that is a benign race, and the version they validate discards what they read.
 */
#if defined(__SANITIZE_THREAD__)
#  define SP_SHIFT_BYTES 0
#else
#  define SP_SHIFT_BYTES 1
#endif

/* leaf with w-byte heads: SP_LEAF_TAGB(w) / 8 words, byte i = tag of entry i */
static inline uint64_t *node_tags(node_t *n, unsigned w) { (void)w; return n->body; }
static inline void     *node_heads_w(node_t *n, unsigned w) { return (char *)n->body + SP_LEAF_HEADS_OFF(w); }
static inline uint64_t *node_heads(node_t *n) { return node_heads_w(n, 8); }   /* a leaf of 8-byte keys */
/* internal: sum[j] = heads[SP_IBLK * j]; separator i is {heads[i], pls[i]} */
static inline uint64_t *node_isum(node_t *n)   { return n->body; }
static inline uint64_t *node_iheads(node_t *n) { return (uint64_t *)((char *)n->body + SP_IHEADS_OFF); }
static inline uint64_t *node_ipls(node_t *n)   { return (uint64_t *)((char *)n->body + SP_IPLS_OFF); }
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
    return w == 8 ? SP_RD(((uint64_t *)h)[i]) : SP_RD(((uint32_t *)h)[i]);
}
static inline void node_hd_set(node_t *n, unsigned w, uint32_t i, uint64_t x)
{
    void *h = node_heads_w(n, w);
    if (w == 8) SP_WR(((uint64_t *)h)[i], x);
    else        SP_WR(((uint32_t *)h)[i], (uint32_t)x);
}
/* run BODY with `heads`: the heads of leaf n as an array of w-byte words (one loop per width, the loop as if typed) */
#define NODE_HEADS_AS(n, w, BODY)                                                             \
    do {                                                                                      \
        if ((w) == 8) { uint64_t *heads = (uint64_t *)node_heads_w((n), 8); BODY; }           \
        else          { uint32_t *heads = (uint32_t *)node_heads_w((n), 4); BODY; }           \
    } while (0)

/* separator i of an internal node: a plain read (its owner), a relaxed one (lock-free readers: validate after), a store */
static inline sp_key_t node_isep(node_t *n, uint32_t i) { return (sp_key_t){node_iheads(n)[i], node_ipls(n)[i]}; }
static inline sp_key_t node_isep_rd(node_t *n, uint32_t i) { return (sp_key_t){SP_RD(node_iheads(n)[i]), SP_RD(node_ipls(n)[i])}; }
static inline void     node_isep_wr(node_t *n, uint32_t i, sp_key_t k)
{
    SP_WR(node_iheads(n)[i], k.h);
    SP_WR(node_ipls(n)[i], k.pl);
}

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

#endif
