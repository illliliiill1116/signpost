/*
 * layout.h -- where everything in a node is (part of node.h: include that).
 *
 * Memory layout (SP_NODE_SIZE bytes):
 *
 *     leaf:      [ header | tags[cap] (pad to 8) | heads[cap] (w bytes each) | vals[cap] ]
 *     internal:  [ header | keys[SP_ICAP] | heads[SP_ICAP] | kids[SP_ICAP] ]
 *
 * A leaf's head width w is the tree's: 8 bytes for a tree of 8-byte keys (its heads are its keys), and
 * SP_REC_W = 4 for a tree with key_of (docs/leaf.md P3: past the prefix, fewer bytes tell keys apart, and
 * the records settle ties; 2 bytes halved the load), so cap is SP_CAP or SP_CAP_REC. Every leaf function takes the tree's kf, and
 * w = SP_LW(kf) is a constant once a caller's kf is (the fast paths are compiled for each). The tags come
 * first, in the cache line the header shares (a get reads the header anyway): values first instead cost a
 * get on 8-byte keys 7%.
 *
 * An internal node keeps its separators whole (keys) and, beside them, each one's 8-byte head from the
 * node's prefix length pfx on (heads): routing compares the heads, and a separator's bytes only where its
 * head equals the key's. In a tree with key_of pfx is the common prefix of the node's fences, which every
 * separator and every key routed through the node share (docs/leaf.md P2); trees of 8-byte keys keep 0.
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
#define SP_ICAP     ((SP_NODE_SIZE - SP_HDR) / (sizeof(sp_key_t) + sizeof(uint64_t) + sizeof(slot_t)))
#define SP_MIN_(a, b) ((a) < (b) ? (a) : (b))
#define SP_MAX_(a, b) ((a) > (b) ? (a) : (b))
#define SP_CAP_MAX  SP_MAX_(SP_CAP, SP_CAP_REC)                    /* the most entries a leaf can hold */
#define SP_MINCAP   SP_MIN_(SP_MIN_(SP_CAP, SP_CAP_REC), SP_ICAP)  /* the fewest any node can */
#define SP_IHEADS_OFF (SP_ICAP * sizeof(sp_key_t))                          /* internal, from body */
#define SP_KIDS_OFF   (SP_IHEADS_OFF + SP_ICAP * sizeof(uint64_t))           /* internal, from body */

/*
 * Upper bound on tree height, derived, never configured.
 *
 * A node splits at its median, so both halves hold >= CAP/2 entries, and a
 * new level appears only when a root that is full splits. (The last node of a
 * level may split 90/10, tree/split.c split_point: then the new last node is the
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
static inline sp_key_t *node_ikeys(node_t *n) { return (sp_key_t *)n->body; }
static inline uint64_t *node_iheads(node_t *n) { return (uint64_t *)((char *)n->body + SP_IHEADS_OFF); }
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
