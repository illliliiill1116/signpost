/*
 * node.h -- node layout and in-node operations.
 *
 * The tree is a B+-tree whose nodes on every level are also a singly linked
 * list ("next"), left to right. Level 0 holds the entries (leaves); an entry
 * (k, child) at level l >= 1 routes keys >= k to `child`.
 *
 * Every node covers [lo, hi):
 *   lo  -- its lower fence. A leaf's moves when entries move between it and
 *          its left neighbour (a shift, tree/shift.c): up when the leaf gives
 *          its first entries away, down when it takes the neighbour's last.
 *          A node's moves up, on any level, when the first leaf under it is
 *          unlinked (tree/del.c). Either way the node, its parent and its left
 *          neighbour are locked. The first node of each level (the sentinel)
 *          has lo == SP_KEY_MIN for good.
 *   hi  -- the fence of its right neighbour, i.e. next->lo (SP_KEY_MAX at the end).
 *          It shrinks when the node splits, grows when a neighbour is
 *          absorbed into it, and moves with its neighbour's lo.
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
 * share more; once they do and two of its heads are equal (the heads no longer tell its keys apart), the
 * heads are taken again from the records (node_leaf_wants_heads, node_leaf_heads_at). An unlink widens a
 * leaf; if its fences now share fewer than pfx bytes, the prefix bytes go back in front of the heads
 * (node_leaf_heads_widen).
 *
 * A leaf's tail. An insert does not look for its key's place: it writes the entry after the last one
 * (node_leaf_append), and the leaf remembers how many of its entries, from the first, are in key order
 * (`sorted`); the rest, the tail, are in the order they came. A lookup does not need the order (it goes by
 * the tags, search.h), so nothing is lost until something does: a scan, a split, a move to a neighbour.
 * That one settles the leaf first (node_leaf_settle, settle.h): the tail is sorted and merged in, once
 * for all of it. A place in a sorted leaf costs an insert a binary search and the move of half the leaf,
 * some twenty cache lines that it touches for nothing else; and among keys whose heads are equal (URLs,
 * paths: most neighbours) the search compares records, five of them on average, each a cache miss, one
 * after the other, under the leaf's lock. Settling reads each record it needs once, all together. A key
 * above every other in a leaf with no tail is in its place at the end, and the leaf stays sorted (keys
 * that arrive in order).
 *
 * Values are stored with release and read with acquire wherever their record may be read (key_of, or
 * the caller of get / scan): a record must be complete before its value can be seen.
 *
 * Files (node.h includes them all, in this order):
 *   layout.h  capacities, where the arrays sit, heads and their widths, node_init
 *   tags.h    the 1-byte fingerprints of a leaf's keys
 *   search.h  exact and optimistic searches
 *   mutate.h  inserts, removals, splits, and a leaf's prefix length
 *   settle.h  a leaf's tail: appends, and the tail sorted in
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
    uint16_t     sorted;  /* leaf: entries [0, sorted) are in key order; [sorted, num) is its tail (below) */
    uint8_t      pfx;     /* a tree with key_of: where the node's heads start, <= the common prefix of lo and hi; else 0 */
    uint8_t      level;   /* 0 = leaf; SP_LEVEL_DEAD once unlinked */
    uint16_t     owner;   /* id of the owning index: node memory is shared and reused */
    uint64_t     body[];
} node_t;

#define SP_LEVEL_DEAD 0xDDu

/* the whole key of a leaf entry: the record's, through key_of (NULL: 8-byte keys, the head is the key) */
typedef struct {
    sp_key_of_fn fn;
    void        *ctx;
} sp_kfn_t;

#include "node/layout.h"
#include "node/tags.h"
#include "node/search.h"
#include "node/mutate.h"
#include "node/settle.h"

#endif
