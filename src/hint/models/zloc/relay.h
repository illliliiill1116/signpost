/*
 * relay.h -- the state of work done a share at a time: tables built from fences (build.c) and the relay
 * that drives it (fit.c) or copies the top table (copy.c). Every field belongs to whoever holds h->building.
 */
#ifndef SP_HINT_ZLOC_RELAY_H
#define SP_HINT_ZLOC_RELAY_H

#include "hint/models/zloc/tab.h"

/* tables being built from fences, a bucket at a time (build.c) */
typedef struct {
    zloc_tab_t *tab;
    uint64_t    b;       /* next bucket to fill */
    size_t      from, to;/* the fences of this table are among [from, to); fence `from` starts at or below bucket b */
} zloc_frame_t;

typedef struct {
    const zloc_lens_t *lens;   /* a whole-tree build: the lens its top table gets */
    hint_fence_t *f;     /* f[0] holds the range's start, f[1..] start inside it, strictly increasing */
    uint64_t     *fp;    /* their projected starts; fp[0] = 0 */
    size_t        n, cap;
    zloc_frame_t  st[SP_ZLOC_MAXDEPTH + 2];
    unsigned      sp;
    zloc_tab_t   *root;
    void        **made;  /* every table allocated, so that a partial build can be dropped */
    size_t        nmade, cap_made;
} zloc_build_t;

enum { ZLOC_IDLE, ZLOC_COPY, ZLOC_FIT };
enum { ZLOC_WALK, ZLOC_KMIN, ZLOC_KMAX, ZLOC_BUILD, ZLOC_PROBE };

typedef struct {
    int         kind;
    zloc_tab_t *src;     /* the top table being replaced (copy; fit of the whole tree); compared, not read, after a fit starts */
    /* copy */
    zloc_tab_t *dst;     /* the new top table (NULL while seeking) */
    uint64_t    off;     /* dst bucket j is src bucket off + j (src buckets below off are dropped) */
    uint64_t    nb;
    uint64_t    filled;  /* dst buckets [0, filled) are done */
    uint64_t    drop;    /* src buckets [0, drop) have been searched for sub-tables to retire */
    int         seek;    /* off is still being sought */
    void      **trees;   /* sub-tables of dropped buckets: retired at publish */
    size_t      ntrees, cap_trees;
    /* fit */
    int         whole;   /* the whole tree (replaces the top table); else bucket [rs, re) of a table at depth pd, width 2^psh */
    uint64_t    rs, re;
    unsigned    pd, psh;
    uint64_t    was;     /* the bucket's entry if it was a sub-table (it must still be at publish), else 0 */
    int         phase;
    uint64_t    resume;  /* the walk goes on from the level-1 node that covers the key with this projection */
    node_t     *walk;    /* the level-1 node that starts at resume, if the last step got there (checked before use) */
    size_t      at;      /* kmin / kmax: the fence reached */
    uint64_t    kmin, kmax;    /* projections of the smallest and largest key */
    zloc_lens_t lens;    /* the projection the relay works in: a whole-tree fit's own (ZLOC_PROBE), else the top table's */
    zloc_build_t b;
} zloc_relay_t;

#endif
