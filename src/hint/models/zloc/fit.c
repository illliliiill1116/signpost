/*
 * fit.c -- the fit relay: a table fitted to the leaves of a key range, the whole tree (the seed; once it
 * has doubled since the top table was fitted, or its top table has run far ahead of it, or keys fall
 * outside the lens) or one bucket (deepen and refit, feedback.c).
 *
 *     whole tree   PROBE ---> WALK ---> KMIN ---> KMAX ---> BUILD ---> publish: CAS of z->top
 *                  the lens   fences    smallest  largest   tables
 *                                       key       key
 *     one bucket              WALK ------------------------> BUILD ---> publish: CAS of the bucket's entry
 *                                  \--- leaves that share a start ------> a segment: CAS of the bucket's entry
 *
 * Each phase can stop when its budget runs out and go on at the next step (a relay: sampled operations
 * take a step each, feedback.c), so a fit of millions of leaves never holds up one operation for long.
 *   WALK    the leaves, through the level-1 nodes above them (sp_node_kids: one read per hundred leaves or
 *           so), a few nodes per step; each step resumes from a fresh descent to the key it had reached. A
 *           bucket's fit also copies each leaf's lo: if some start at one projection, the bucket becomes a
 *           segment (seg.h) rather than a table
 *   KMIN    the whole tree's range: its smallest key (the first leaf that holds keys; sp_node_read) ...
 *   KMAX    ... and its largest (the last)
 *   BUILD   the tables, a few buckets per step (build.c), privately
 *   publish one CAS: the top table by replacing z->top; a bucket by locating it again from z->top (what was
 *           there may have changed meanwhile: then the work is dropped)
 * Nothing is shared with the live tables, so deepen and refit go on meanwhile (not on the relay's own
 * bucket). A bucket's fit is first run at once, up to SP_ZLOC_FIT_NOW units; only a big one goes on as the
 * relay.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/* ---- the lens of a whole-tree fit ---- */

/* the smallest key whose projection under the lens is `proj` (the prefix, then proj's 8 bytes; cut at the longest key), in buf */
static sp_key_t lens_key(const zloc_lens_t *lens, uint64_t proj, uint8_t buf[SP_KEY_MAX_LEN])
{
    if (!lens->offset) return sp_key_from_proj(proj, 0);
    size_t len = lens->offset + 8 < SP_KEY_MAX_LEN ? lens->offset + 8 : SP_KEY_MAX_LEN;
    for (size_t i = 0; i < len; i++)                        /* byte i: from the prefix's words, then from proj, big-endian */
        buf[i] = (uint8_t)(i < lens->offset ? lens->prefix[i / 8] >> (56 - 8 * (i % 8)) : proj >> (56 - 8 * (i - lens->offset)));
    return sp_key_from_bytes(buf, len);
}

/*
 * The smallest key of the bucket that starts at projection `start`: lens_key with the zero bytes at its end
 * dropped (a projection pads a short key with zeros, so a key that ends there projects the same and is smaller).
 * A segment's first route key: every key the bucket gets is at or above it.
 */
static sp_key_t bucket_key(const zloc_lens_t *lens, uint64_t start, uint8_t buf[SP_KEY_MAX_LEN])
{
    uint8_t  word[8];
    size_t   len = lens->offset;
    for (size_t i = 0; i < lens->offset; i++) buf[i] = (uint8_t)(lens->prefix[i / 8] >> (56 - 8 * (i % 8)));
    for (int i = 0; i < 8; i++) word[i] = (uint8_t)(start >> (56 - 8 * i));
    size_t used = 8;
    while (used && !word[used - 1]) used--;
    if (len + used > SP_KEY_MAX_LEN) used = SP_KEY_MAX_LEN - len;
    memcpy(buf + len, word, used);
    return sp_key_from_bytes(buf, len + used);
}

static int lens_eq(const zloc_lens_t *a, const zloc_lens_t *b)
{
    return a->offset == b->offset && !memcmp(a->prefix, b->prefix, sizeof a->prefix);
}

/*
 * The lens of a whole-tree fit (tab.h): the common prefix of the smallest and the largest key, less
 * SP_ZLOC_LENS_ROOM bytes. They are read in one go (a key read from a record is only good during this
 * operation). Anything odd (empty leaves at either end, a node being written) gives offset 0.
 */
static void lens_probe(struct sp *t, zloc_lens_t *lens)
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

/* ---- starting and dropping ---- */

void zloc_relay_drop(zloc_relay_t *relay)
{
    if (relay->kind == ZLOC_COPY) free(relay->copy.dst);    /* alone: the sub-tables it holds still belong to src */
    build_drop(&relay->fit.build, 0);
    free(relay->copy.dropped);
    memset(relay, 0, sizeof *relay);
}

void hint_zloc_relay_abandon(hint_zloc_t *z) { zloc_relay_drop(&z->relay); }

/* a fit of the whole tree (target NULL: replaces the top table) or of the bucket `target`, in relay. Holding z->building. */
static void fit_init(hint_zloc_t *z, zloc_relay_t *relay, const zloc_bucket_t *target)
{
    memset(relay, 0, sizeof *relay);
    zloc_fit_t *fit = &relay->fit;
    relay->kind = ZLOC_FIT;
    fit->build.lens = &fit->lens;
    if (target) {
        fit->target = *target;
        fit->phase  = ZLOC_WALK;
        fit->resume = target->start;
        fit->build.keys = ZLOC_ON(SEGMENT);                 /* the leaves' lo, in case it becomes a segment */
        memcpy(&fit->lens, zloc_lens(__atomic_load_n(&z->top, __ATOMIC_ACQUIRE)), sizeof fit->lens);
        return;
    }
    fit->whole  = 1;
    fit->target = (zloc_bucket_t){.start = 0, .end = UINT64_MAX};
    fit->phase  = ZLOC_PROBE;
    relay->src  = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    build_reserve(&fit->build, SP_RD(z->leaves) + SP_RD(z->leaves) / 4 + 256);   /* room for every leaf at once: growing a big array copies it */
}

void zloc_fit_whole(hint_zloc_t *z)
{
    fit_init(z, &z->relay, NULL);
    SP_WR(z->duty, 1);
}

int zloc_fit_running(const hint_zloc_t *z, const zloc_bucket_t *target)
{
    const zloc_relay_t *relay = &z->relay;
    return relay->kind == ZLOC_FIT && !relay->fit.whole && relay->fit.target.start == target->start &&
           relay->fit.target.depth == target->depth;
}

/* ---- the phases ---- */

/*
 * WALK: the leaves of the target through the level-1 nodes above them, from fit->resume on. A step goes
 * on from the node where the last one stopped (level-1 nodes are never unlinked, but it is checked: it
 * must still start at fit->resume), else from a fresh descent. 1: done; 0: more (or a node was being
 * written: the next step tries again); -1: out of memory or no level 1. Costs: a fence 4 units, a descent 64.
 *
 * The fences it keeps, for the target [start, end):
 *
 *     leaves     | A      | B   |  C  | D    | E   | F ...
 *     target              start                    end
 *     fences     [0] = B: the last leaf starting at or below start (it holds start; its lo is not kept)
 *                [1] = C, [2] = D, [3] = E: every leaf starting strictly inside, in order
 *
 * A leaf that starts where the fence before it does (dup) sets that fence's dup flag; a build with keys (a
 * bucket's fit) keeps it as a fence too, for a segment, and the lo of F, the first leaf past end, as the bound.
 */
static int fit_walk(zloc_fit_t *fit, struct sp *t, long *budget)
{
    zloc_build_t  *build = &fit->build;
    const uint64_t start = fit->target.start, end = fit->target.end;
    hint_fence_t   kids[SP_CAP];
    hint_node_t    parent_node;                             /* the level-1 node read with them */
    node_t        *parent = fit->walk_node;
    size_t         nkids  = parent ? sp_node_kids(t, parent, kids, SP_CAP, &parent_node) : 0;
    uint8_t        key_buf[SP_KEY_MAX_LEN];
    if (!nkids || parent_node.level != 1 || zloc_proj_lens(&fit->lens, parent_node.lo) != fit->resume) {
        if (!(parent = sp_node_cover(t, lens_key(&fit->lens, fit->resume, key_buf), 1))) return -1;
        *budget -= 64;
        nkids = 0;
    }
    while (*budget > 0) {
        if (!nkids && (!(nkids = sp_node_kids(t, parent, kids, SP_CAP, &parent_node)) || parent_node.level != 1)) {
            fit->walk_node = NULL;
            return 0;
        }
        *budget -= 16 + 4 * (long)nkids;
        for (size_t i = 0; i < nkids; i++) {
            uint64_t lo_proj = zloc_start_lens(&fit->lens, kids[i].lo);
            if (zloc_proj_lens(&fit->lens, kids[i].lo) >= end) {   /* by lo's projection: where its keys land */
                if (build->keys && build_copy_key(build, kids[i].lo, &build->bound_off, &build->bound_len)) return -1;
                build->has_bound = build->keys;
                return 1;
            }
            if (!build->count || lo_proj <= start) {        /* the leaf that holds start: the last one starting at or below it */
                if (!build->count && build_add(build, kids[i].leaf, 0, SP_KEY_MIN)) return -1;
                build->fences[0] = (hint_fence_t){.lo = SP_KEY_MIN, .leaf = kids[i].leaf};
                continue;
            }
            fit->walked++;
            size_t   last = build->count - 1;
            uint64_t prev = last ? build->fence_proj[last] : start;
            if (lo_proj < prev || (lo_proj == prev && !last)) continue;   /* out of order: read across a change */
            if (lo_proj == prev) {                          /* starts where fence `last` does: no projection tells them apart */
                if (!build->dup[last]) build->dups++;
                build->dup[last] = 1;
                if (!build->keys || !sp_key_lt(build_key(build, last), kids[i].lo)) continue;   /* kept, ordered by its bytes */
            }
            if (build_add(build, kids[i].leaf, lo_proj, kids[i].lo)) return -1;
        }
        uint64_t hi_proj = zloc_proj_lens(&fit->lens, parent_node.hi);   /* (lo's projection, as above: not its start) */
        if (parent_node.next && hi_proj >= end && build->keys) {   /* the next node's first leaf is past end: the bound */
            if (build_copy_key(build, parent_node.hi, &build->bound_off, &build->bound_len)) return -1;
            build->has_bound = 1;
        }
        if (!parent_node.next || hi_proj >= end) return 1;
        fit->resume    = hi_proj;                           /* the next level-1 node starts where this one ends */
        fit->walk_node = parent = parent_node.next;
        nkids = 0;
    }
    return 0;
}

/* KMIN: the first fence whose leaf holds keys (below a window, many do not). 1 found, 0 more, -1 no keys at all. */
static int fit_kmin(zloc_fit_t *fit, struct sp *t, long *budget)
{
    zloc_build_t *build = &fit->build;
    hint_node_t   leaf;
    for (; fit->fence_at < build->count && *budget > 0; fit->fence_at++, *budget -= 64)
        if (sp_node_read(t, build->fences[fit->fence_at].leaf, &leaf) && leaf.level == 0 && leaf.num) {
            fit->min_proj = zloc_proj_lens(&fit->lens, leaf.first);
            return 1;
        }
    return fit->fence_at == build->count ? -1 : 0;
}

/* KMAX: the last fence whose leaf holds keys, going down from fit->fence_at. 1 found (or only the first leaf held keys), 0 more. */
static int fit_kmax(zloc_fit_t *fit, struct sp *t, long *budget)
{
    hint_node_t leaf;
    for (; fit->fence_at > 0 && *budget > 0; *budget -= 64) {
        fit->fence_at--;
        if (sp_node_read(t, fit->build.fences[fit->fence_at].leaf, &leaf) && leaf.level == 0 && leaf.num) {
            fit->max_proj = zloc_proj_lens(&fit->lens, leaf.last);
            return 1;
        }
    }
    if (fit->fence_at > 0) return 0;
    fit->max_proj = fit->min_proj;
    return 1;
}

/* the top table's geometry: [min_proj, max_proj] and a quarter more, for keys that keep growing. -1 out of memory. */
static int setup_whole(zloc_fit_t *fit)
{
    zloc_build_t *build = &fit->build;
    uint64_t base = fit->min_proj, max = fit->max_proj < base ? base : fit->max_proj;
    uint64_t room = (max - base) / 4;
    uint64_t last = max + room < max ? UINT64_MAX : max + room;   /* (no wrap past the top) */
    return build_table(build, base, last, build->count, build->fences[0].leaf, 0, 0, build->count) ? 0 : -1;
}

/* a bucket's table: from its first leaf start inside to its last, a quarter more within the bucket. 1 if too few starts, -1 out of memory. */
static int setup_bucket(zloc_fit_t *fit)
{
    zloc_build_t *build = &fit->build;
    if (build->count < 1 + SP_ZLOC_T || build->fence_proj[build->count - 1] <= build->fence_proj[1]) return 1;
    uint64_t first = build->fence_proj[1], last = build->fence_proj[build->count - 1], room = (last - first) / 4;
    if (last >= fit->target.end) last = fit->target.end - 1;                        /* (a start one past the bucket) */
    else last = fit->target.end - 1 - last < room ? fit->target.end - 1 : last + room;   /* not past the bucket */
    return build_table(build, first, last, build->count - 1, build->fences[0].leaf, fit->target.depth + 1, 1, build->count) ? 0 : -1;
}

/* ---- publishing ---- */

/* the entry of bucket `target`, found from the top table again (NULL if the hierarchy no longer has it) */
static uint64_t *find_entry(zloc_tab_t *tab, const zloc_bucket_t *target)
{
    uint64_t start = target->start;
    while (tab) {
        if (start < tab->base) return NULL;
        uint64_t bucket = (start - tab->base) >> tab->shift;
        if (bucket >= tab->nbuckets) return NULL;
        if (tab->depth == target->depth)                    /* the table it was in: same width, same bucket start */
            return tab->shift == target->shift && zloc_bucket_start(tab, bucket) == start ? &tab->entry[bucket] : NULL;
        uint64_t entry = SP_RD_ACQ(tab->entry[bucket]);
        if (!hent_is_sub(entry) || hent_is_seg(entry)) return NULL;
        tab = hent_sub_ptr(entry);
    }
    return NULL;
}

/* the new top table replaces relay->src, unless the top table changed meanwhile */
static int publish_whole(hint_zloc_t *z, zloc_relay_t *relay)
{
    zloc_build_t *build = &relay->fit.build;
    zloc_tab_t   *expected = relay->src;
    if (!__atomic_compare_exchange_n(&z->top, &expected, build->root, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 0;
    if (expected) zloc_retire_tree(expected);
    size_t leaves = 1 + relay->fit.walked;                  /* every leaf walked, those that shared a start too */
    __atomic_store_n(&z->leaves, leaves, __ATOMIC_RELAXED);              /* a recount; events in flight make it approximate */
    __atomic_store_n(&z->built_leaves, leaves, __ATOMIC_RELAXED);
    return 1;
}

/* the new table becomes the target bucket's entry, unless the bucket changed meanwhile */
static int publish_bucket(hint_zloc_t *z, zloc_fit_t *fit)
{
    zloc_tab_t *top  = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    uint64_t   *slot = top && lens_eq(zloc_lens(top), &fit->lens) ? find_entry(top, &fit->target) : NULL, entry;
    if (!slot || !hent_make_sub(fit->build.root, &entry)) return 0;
    uint64_t old = SP_RD_ACQ(*slot);
    /* still what the fit was for: the same sub-table (refit), or still a leaf pair (deepen) */
    int same = fit->target.old_entry ? hent_is_sub(old) && old == fit->target.old_entry : !hent_is_sub(old);
    if (!same || !__atomic_compare_exchange_n(slot, &old, entry, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;
    if (hent_is_sub(old)) {                                 /* a sub-table, or a segment whose leaves now start apart */
        zloc_retire_entry(old);
        __atomic_fetch_add(&z->refits, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&z->deepened, 1, __ATOMIC_RELAXED);
    }
    return 1;
}

/*
 * A crowded bucket whose leaves the projection cannot tell apart (some start at one projection: the pages of
 * one site, titles that begin alike) gets a segment (seg.h): a small directory of its leaves that compares key
 * bytes, made from the fit's fences and their copied lo. It replaces the bucket's leaf pair (deepen), or the
 * segment it had (a refit of it), unless the bucket changed meanwhile.
 */
static int publish_segment(hint_zloc_t *z, zloc_fit_t *fit)
{
    uint8_t     buf[SP_KEY_MAX_LEN];
    zloc_seg_t *seg = zloc_seg_build(&fit->build, bucket_key(&fit->lens, fit->target.start, buf));
    if (!seg) return 0;
    zloc_tab_t *top  = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    uint64_t   *slot = top && lens_eq(zloc_lens(top), &fit->lens) ? find_entry(top, &fit->target) : NULL, entry;
    if (!slot || !hent_make_ptr(seg, 1, &entry)) { zloc_seg_free(seg); return 0; }
    uint64_t old  = SP_RD_ACQ(*slot);
    int      same = fit->target.old_entry ? old == fit->target.old_entry : !hent_is_sub(old);
    if (!same || !__atomic_compare_exchange_n(slot, &old, entry, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        zloc_seg_free(seg);                                 /* never published: no reader has it */
        return 0;
    }
    if (hent_is_sub(old)) zloc_retire_entry(old);
    __atomic_fetch_add(&z->segments, 1, __ATOMIC_RELAXED);
    return 1;
}

static void fit_publish(hint_zloc_t *z, zloc_relay_t *relay)
{
    int ok = relay->fit.whole ? publish_whole(z, relay) : publish_bucket(z, &relay->fit);
    if (ok && relay == &z->relay) __atomic_fetch_add(&z->relays, 1, __ATOMIC_RELAXED);
    if (ok) build_drop(&relay->fit.build, 1);               /* the tables are the hierarchy's now */
    zloc_relay_drop(relay);
}

/* ---- the steps ---- */

/* a share of the fit in relay, about `budget` units; returns 1 if it made progress */
int zloc_fit_step(hint_zloc_t *z, zloc_relay_t *relay, struct sp *t, long budget)
{
    zloc_fit_t *fit = &relay->fit;
    long        given = budget;
    while (budget > 0 && relay->kind == ZLOC_FIT) {
        int rc;
        switch (fit->phase) {
        case ZLOC_PROBE:                                    /* two descents and two leaf reads */
            lens_probe(t, &fit->lens);
            budget -= 256;
            fit->phase = ZLOC_WALK;
            break;
        case ZLOC_WALK: {
            size_t had = fit->build.count;
            rc = fit_walk(fit, t, &budget);
            if (rc < 0 || (rc > 0 && !fit->build.count)) { zloc_relay_drop(relay); return 1; }
            if (!rc) return fit->build.count != had;        /* out of budget, or a node being written */
            if (fit->whole) {
                fit->phase    = ZLOC_KMIN;
                fit->fence_at = 0;
            } else {
                fit->phase = ZLOC_BUILD;
                if (fit->build.dups && fit->build.keys) {   /* crowded, but not apart: a segment */
                    publish_segment(z, fit);
                    zloc_relay_drop(relay);
                    return 1;
                }
                if (setup_bucket(fit)) { zloc_relay_drop(relay); return 1; }
            }
            break;
        }
        case ZLOC_KMIN:
            rc = fit_kmin(fit, t, &budget);
            if (rc < 0) { zloc_relay_drop(relay); return 1; }
            if (rc) { fit->phase = ZLOC_KMAX; fit->fence_at = fit->build.count; }
            break;
        case ZLOC_KMAX:
            if (fit_kmax(fit, t, &budget)) {
                fit->phase = ZLOC_BUILD;
                if (setup_whole(fit)) { zloc_relay_drop(relay); return 1; }
            }
            break;
        case ZLOC_BUILD:
            rc = build_step(&fit->build, &budget);
            if (rc < 0) { zloc_relay_drop(relay); return 1; }
            if (rc) fit_publish(z, relay);
            break;
        }
    }
    return budget < given;
}

int hint_zloc_build(hint_zloc_t *z, struct sp *t)
{
    zloc_tab_t *before = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    hint_zloc_relay_abandon(z);
    zloc_fit_whole(z);
    for (int idle = 0; z->relay.kind == ZLOC_FIT && idle < 1000; )
        idle = zloc_fit_step(z, &z->relay, t, __LONG_MAX__ / 2) ? 0 : idle + 1;    /* a node being written: try again */
    if (z->relay.kind) hint_zloc_relay_abandon(z);
    if (__atomic_load_n(&z->top, __ATOMIC_ACQUIRE) == before) return -1;
    __atomic_fetch_add(&z->rebuilds, 1, __ATOMIC_RELAXED);
    SP_WR(z->want_whole, 0);
    return 0;
}

/* the work a fit done at once may take: SP_ZLOC_DEEPEN_CAP leaves, walked at ~4 units each and built at up to ~4 buckets of ~3, with room to spare */
#define SP_ZLOC_FIT_NOW (ZLOC_ON(RELAY) ? 32L * SP_ZLOC_DEEPEN_CAP : __LONG_MAX__ / 2)

/*
 * Fit the bucket `target` (a crowded leaf pair: deepen; a sub-table outgrown: refit). Done at once, as far
 * as SP_ZLOC_FIT_NOW units take it; a fit that needs more (or `big`, known to) goes on as the relay, if
 * none is running. Holding z->building.
 */
void zloc_fit_bucket(hint_zloc_t *z, struct sp *t, zloc_bucket_t target, int big)
{
    if (target.depth >= SP_ZLOC_MAXDEPTH || !ZLOC_ON(SUBTABLES)) return;
    if (!ZLOC_ON(RELAY)) big = 0;
    if (big) {
        if (z->relay.kind == ZLOC_IDLE) {
            fit_init(z, &z->relay, &target);
            SP_WR(z->duty, 1);
        }
        return;
    }
    zloc_relay_t now;                                       /* a fit of its own, outside z->relay */
    fit_init(z, &now, &target);
    zloc_fit_step(z, &now, t, SP_ZLOC_FIT_NOW);
    if (now.kind == ZLOC_IDLE) return;                      /* published, or nothing to fit */
    /* only a fit that is big goes on as the relay; one that stopped at a node being written (a hot end of the
       tree) is dropped: handing it on keeps every thread's sampled operations at the relay's lock */
    if (z->relay.kind != ZLOC_IDLE || (ZLOC_ON(RELAY) && now.fit.build.count < SP_ZLOC_DEEPEN_CAP / 2)) {
        zloc_relay_drop(&now);
        return;
    }
    z->relay = now;                                         /* the rest by relay */
    z->relay.fit.build.lens = &z->relay.fit.lens;           /* (it pointed into `now`) */
    SP_WR(z->duty, 1);
}
