/*
 * relay.h -- the state of work done a share at a time: tables built from fences (build.c) and the relay
 * that drives it (fit.c) or copies the top table (copy.c). Every field belongs to whoever holds z->building.
 */
#ifndef SP_HINT_ZLOC_RELAY_H
#define SP_HINT_ZLOC_RELAY_H

#include "hint/models/zloc/tab.h"

/* ---- tables being built from fences, a bucket at a time (build.c) ---- */

/* a table on the build stack: its buckets are filled left to right */
typedef struct {
    zloc_tab_t *tab;
    uint64_t    bucket;     /* the next bucket to fill */
    size_t      from, to;   /* the fences of this table are among [from, to); fence `from` starts at or below `bucket` */
} zloc_frame_t;

typedef struct {
    const zloc_lens_t *lens;     /* the lens a top table gets */
    hint_fence_t *fences;        /* fences[0] holds the range's start, fences[1..] start inside it, strictly increasing */
    uint64_t     *fence_proj;    /* their projected starts; fence_proj[0] = 0 */
    size_t        count, cap;
    zloc_frame_t  stack[SP_ZLOC_MAXDEPTH + 2];
    unsigned      nframes;       /* frames on the stack */
    zloc_tab_t   *root;
    void        **made;          /* every table allocated, so that a partial build can be dropped */
    size_t        nmade, cap_made;
} zloc_build_t;

/* ---- relays ---- */

enum { ZLOC_IDLE, ZLOC_COPY, ZLOC_FIT };                     /* what the relay is doing */

/* the phases of a fit, in order; a bucket's fit starts at WALK and skips KMIN and KMAX */
enum { ZLOC_PROBE, ZLOC_WALK, ZLOC_KMIN, ZLOC_KMAX, ZLOC_BUILD };

/* a bucket that a fit replaces with a table fitted to its leaves (deepen: a leaf pair; refit: a sub-table) */
typedef struct {
    uint64_t start, end;    /* its projected keys [start, end) */
    unsigned depth, shift;  /* the table it is in: depth and bucket width 2^shift (found again from the top at publish) */
    uint64_t old_entry;     /* its entry if a sub-table (refit: it must still be there at publish), else 0 */
} zloc_bucket_t;

/* the copy relay (copy.c): a top table with more buckets */
typedef struct {
    zloc_tab_t *dst;        /* the new top table (NULL while seeking) */
    uint64_t    skip;       /* dst bucket j is src bucket skip + j (src buckets below skip are dropped) */
    uint64_t    nbuckets;   /* dst's */
    uint64_t    filled;     /* dst buckets [0, filled) are done */
    uint64_t    dropped;    /* src buckets [0, dropped) have been searched for sub-tables to retire */
    int         seeking;    /* skip is still being sought */
    void      **dropped_subs;          /* sub-tables of dropped buckets: retired at publish */
    size_t      ndropped_subs, cap_dropped_subs;
} zloc_copy_t;

/* the fit relay (fit.c): a table fitted to the leaves of a range */
typedef struct {
    int           whole;        /* the whole tree (replaces the top table; target is [0, UINT64_MAX)); else target's bucket */
    zloc_bucket_t target;
    int           phase;
    uint64_t      resume;       /* the walk goes on from the level-1 node that covers the key with this projection */
    node_t       *walk_node;    /* the level-1 node that starts at resume, if the last step got there (checked before use) */
    size_t        fence_at;     /* KMIN / KMAX: the fence reached */
    uint64_t      min_proj, max_proj;   /* projections of the smallest and largest key */
    zloc_lens_t   lens;         /* the projection the fit works in: a whole-tree fit's own (PROBE), else the top table's */
    size_t        walked;       /* leaves inside the target the walk read, those that shared a start with another too */
    zloc_build_t  build;
} zloc_fit_t;

typedef struct {
    int         kind;
    zloc_tab_t *src;        /* the top table being replaced (copy; fit of the whole tree); compared, not read, after a fit starts */
    zloc_copy_t copy;
    zloc_fit_t  fit;
} zloc_relay_t;

#endif
