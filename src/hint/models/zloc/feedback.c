/*
 * feedback.c -- what operations report back (outside the tree's locks), and the share of the relay that
 * sampled operations take.
 *
 *     hint_zloc_feedback_slow(key, obs)
 *       |
 *       +-- a relay or the seed is pending, and this operation is sampled ---> duty: one step
 *       |
 *       +-- a direct hit ---------------------------------------------------> done
 *       |
 *       +-- the key is outside the lens' prefix ---------------------------> outside_lens: fit the whole tree
 *       +-- the key is above the top table -------------------------------> above_top: copy relay (or fit)
 *       |
 *       +-- locate the entry that served it
 *             +-- in a leaf pair -----------------------------------------> repair: rewrite it
 *             +-- a bad landing (2+ steps right, or gave up):
 *                   +-- in a leaf pair, the bucket crowded ---------------> deepen: a table of its own
 *                   +-- above a sub-table's fitted range -----------------> refit the sub-table
 *
 *   repair   a landing that needed hops or was rejected: one CAS on the entry that served it.
 *   deepen   a landing that needed 2+ steps or gave up in a leaf-pair bucket that is crowded (SP_ZLOC_T or
 *            more leaves start inside it): the bucket becomes a table fitted to them (zloc_fit_bucket).
 *   refit    bad landings of a sub-table (keys above its fitted range) are counted, one in four (reader
 *            sampling); at a quarter of its bucket count, the sub-table is fitted again to the leaves of
 *            its parent bucket.
 *   above / outside the lens  keys above the top table start a copy relay (copy.c); keys outside the
 *            lens' prefix, or a top table far too wide for the leaves, a whole-tree fit (fit.c).
 *   segment  a deepen that finds the bucket's leaves crowded but not apart (some start at one projection)
 *            makes the bucket a segment instead of a table (fit.c, publish_segment; seg.h). A segment that
 *            missed a change (stale: a full node, a busy lock) is fitted again by the next landing through it
 *            that was not a hit; one with bad landings (2+ steps, or gave up), once enough of them came.
 *   duty     while a relay or the seed is pending, one sampled operation in SP_ZLOC_RELAY_EVERY takes
 *            z->building and does a step.
 */
#include "hint/hint.h"
#include "hint/models/zloc/internal.h"

/* ---- helpers ---- */

/* z->building: one structural change at a time. Trying is a plain read first: a failed CAS would still take the line. */
static int building_trylock(hint_zloc_t *z)
{
    uint32_t zero = 0;
    if (SP_RD(z->building)) return 0;
    return __atomic_compare_exchange_n(&z->building, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void building_unlock(hint_zloc_t *z) { __atomic_store_n(&z->building, 0, __ATOMIC_RELEASE); }

/* xorshift64 on a shared word: racy on purpose, only the spread of its values matters */
static inline uint64_t zloc_random(hint_zloc_t *z)
{
    uint64_t x = SP_RD(z->rng);
    x = x ? x : 0x2545F4914F6CDD1Dull;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    SP_WR(z->rng, x);
    return x;
}

/*
 * One sampled bad landing for `tab` (one in four is counted): is it time to act on it? `threshold` is
 * its share: a refit walks about as many leaves as the table has buckets, so it waits for a quarter of
 * that many counted (a full share of real) bad landings, which pays for it. The count restarts at every
 * attempt, so a refit that cannot help is not retried on every landing.
 */
static int count_bad(zloc_tab_t *tab, uint64_t random, uint64_t threshold)
{
    if (random % 4) return 0;
    uint32_t counted = __atomic_add_fetch(&tab->bad_landings, 1, __ATOMIC_RELAXED);
    if (counted < threshold) return 0;
    SP_WR(tab->bad_landings, 0);
    return 1;
}

/* a bad landing: 2+ steps right, or it gave up walking */
static int bad_landing(const hint_obs_t *obs)
{
    return obs->outcome == SP_OBS_FALLBACK || (obs->outcome == SP_OBS_WALKED && obs->hops >= 2);
}

/* a fit of target may start: no copy relay (it moves sub-tables: wait) and no fit of that bucket running. Holding z->building. */
static int may_fit(const hint_zloc_t *z, const zloc_bucket_t *target)
{
    return z->relay.kind != ZLOC_COPY && !zloc_fit_running(z, target);
}

/* ---- duty: the relay's steps ---- */

static __thread uint32_t sampled_hits;               /* per-thread sampling of hits while there is duty */

/* the sampled operation's share of the work everything waits for: the seed, or a relay step. Holding z->building. */
static void duty(hint_zloc_t *z, struct sp *t)
{
    zloc_tab_t   *top   = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    zloc_relay_t *relay = &z->relay;
    long          step  = ZLOC_ON(RELAY) ? SP_ZLOC_RELAY_STEP : __LONG_MAX__ / 2;   /* (ablation: all in one go) */
    if (relay->kind == ZLOC_COPY) {
        zloc_copy_step(z, t, step);
    } else if (relay->kind == ZLOC_FIT) {
        zloc_fit_step(z, relay, t, step);
    } else if (SP_RD(z->want_whole)) {
        SP_WR(z->want_whole, 0);
        if (!top) hint_zloc_build(z, t);                    /* the seed: small, in one go */
        else if (SP_RD(z->leaves) > 2 * SP_RD(z->built_leaves) + 16) zloc_fit_whole(z);   /* not done meanwhile */
    }
    SP_WR(z->duty, (uint32_t)(relay->kind != ZLOC_IDLE || SP_RD(z->want_whole)));
}

/* ---- a bad landing, by where the key fell ---- */

/*
 * repair: the entry at `at`, which served the key, recomputed from the leaf the operation really ended on.
 * That leaf either holds the bucket's start (it becomes the pair's leaf, its right neighbour the next), or
 * starts inside the bucket (it becomes the next).
 *
 * Not when the key went to the entry's `next` and walked on from it: that next starts at or below the key
 * and is inside the bucket, so the entry is not stale, the bucket just holds more leaves than a pair names
 * (fewer than SP_ZLOC_T: no deepen). Rewriting the next to the leaf of each such key only moved the walk to
 * the others, a node read and a store on the table every time (on Wikipedia titles 10% of instructions).
 */
static void repair(hint_zloc_t *z, struct sp *t, zloc_tab_t *top, const zloc_where_t *at, const hint_obs_t *obs,
                   uint64_t key_proj)
{
    zloc_tab_t *tab = at->tab;
    uint64_t    held = SP_RD(tab->entry[at->bucket]);
    if (hent_is_sub(held)) return;                          /* a segment (locate stops at one): not a leaf pair */
    if (obs->outcome == SP_OBS_WALKED && hent_next_at(held) && ((key_proj - at->start) >> tab->unit) >= hent_next_at(held))
        return;
    node_t     *leaf = obs->leaf;
    hint_node_t ended;
    if (!sp_node_read(t, leaf, &ended) || ended.level != 0) return;   /* changed since the operation: the next one repairs */
    HINT_TOUCH(&tab->entry[at->bucket]);
    uint64_t old = SP_RD(tab->entry[at->bucket]), lo_proj = zloc_start(top, ended.lo), entry;
    if (lo_proj <= at->start) {
        entry = hent_make(at->start, tab->shift, node_number(leaf), node_number(ended.next),
                          ended.next ? zloc_start(top, ended.hi) : 0);
    } else {                                                /* the leaf starts inside the bucket: it is the `next` */
        entry = hent_make(at->start, tab->shift, hent_leaf(old), node_number(leaf), lo_proj);
    }
    if (entry != old && !hent_is_sub(old) &&                /* (a deepen made it a sub-table meanwhile: that stays) */
        __atomic_compare_exchange_n(&tab->entry[at->bucket], &old, entry, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        __atomic_fetch_add(&z->repairs, 1, __ATOMIC_RELAXED);
}

/*
 * Whether SP_ZLOC_T or more leaves after n (the entry's leaf) hold keys of the bucket [start, end): their
 * lo's projection (not their start, tab.h) is in it. Read from n, a few leaves at most. A bad landing does not always mean a crowded bucket (a stale entry does it too),
 * and a fit costs a descent and a level-1 node's children before it can tell: this is the cheap way to say no.
 */
static int crowded(struct sp *t, const zloc_tab_t *top, uint64_t start, uint64_t end, node_t *n)
{
    hint_node_t leaf;
    unsigned    hops = 0, inside = 0;
    for (; n; n = leaf.next, hops++) {
        if (hops == 64 + SP_ZLOC_T || !sp_node_read(t, n, &leaf) || leaf.level != 0) return 0;
        if (hops == 0) {
            if (zloc_start(top, leaf.lo) > start) return 0;   /* the entry names a leaf above the bucket: stale */
            continue;
        }
        uint64_t lo_proj = zloc_proj(top, leaf.lo);
        if (lo_proj >= end) return 0;
        if (lo_proj >= start && ++inside >= SP_ZLOC_T) return 1;
    }
    return 0;
}

/* the key is outside the lens' prefix: if the leaf it reached holds such keys, the whole tree is fitted again */
static void outside_lens(hint_zloc_t *z, struct sp *t, zloc_tab_t *top, const hint_obs_t *obs, uint64_t random)
{
    hint_node_t ended;
    int first_side, last_side;
    if (!count_bad(top, random, 16) || !obs->leaf || !sp_node_read(t, obs->leaf, &ended) || ended.level != 0 || !ended.num)
        return;
    zloc_proj_side(zloc_lens(top), ended.first, &first_side);
    zloc_proj_side(zloc_lens(top), ended.last, &last_side);
    if (!(first_side || last_side) || !building_trylock(z)) return;
    if (z->relay.kind == ZLOC_IDLE && __atomic_load_n(&z->top, __ATOMIC_ACQUIRE) == top) zloc_fit_whole(z);
    building_unlock(z);
}

/*
 * The key is above the top table: it gets twice the buckets (a copy relay), unless that is already 4 times
 * what the leaves call for (keys that leap over voids): then the whole tree is fitted again, which also compacts.
 */
static void above_top(hint_zloc_t *z, zloc_tab_t *top, uint64_t random)
{
    if (!count_bad(top, random, 16) || !building_trylock(z)) return;
    if (z->relay.kind == ZLOC_IDLE && __atomic_load_n(&z->top, __ATOMIC_ACQUIRE) == top) {
        int too_wide = top->nbuckets > 4 * SP_ZLOC_BPL * SP_RD(z->leaves) + 64;
        if (!ZLOC_ON(COPY) || too_wide) zloc_fit_whole(z);
        else                            zloc_copy_start(z, top, 1);
    }
    building_unlock(z);
}

/* deepen: the leaf-pair bucket at `at`, if crowded, becomes a table of its own */
static void deepen(hint_zloc_t *z, struct sp *t, zloc_tab_t *top, const zloc_where_t *at)
{
    if (!building_trylock(z)) return;
    zloc_bucket_t target = bucket_of(at->tab, at->bucket, 0);
    if (may_fit(z, &target)) {
        uint64_t old = SP_RD_ACQ(at->tab->entry[at->bucket]);
        if (!hent_is_sub(old) &&
            (!ZLOC_ON(CROWDED) || crowded(t, top, target.start, target.end, node_from_index(hent_leaf(old)))))
            zloc_fit_bucket(z, t, target, 0);
    }
    building_unlock(z);
}

/* a landing through the segment entry `entry` at `at` that was not a hit: fit its bucket again if it is stale, or bad enough */
static void refit_segment(hint_zloc_t *z, struct sp *t, const zloc_where_t *at, uint64_t entry, const hint_obs_t *obs,
                          uint64_t random)
{
    zloc_seg_t *seg = hent_sub_ptr(entry);
    int bad = bad_landing(obs) || obs->outcome == SP_OBS_REJECTED;   /* (a segment's leaf rejected: it is stale too) */
    if (!SP_RD(seg->stale) && !(bad && count_bad(at->tab, random, 8))) return;
    if (!building_trylock(z)) return;
    zloc_bucket_t target = bucket_of(at->tab, at->bucket, entry);
    if (may_fit(z, &target) && SP_RD_ACQ(at->tab->entry[at->bucket]) == entry) {
        SP_WR(seg->stale, 0);                               /* one try per change it missed: a fit that cannot publish is not retried at once */
        zloc_fit_bucket(z, t, target, 0);
    }
    building_unlock(z);
}

/*
 * refit: the key is above the fitted range of the sub-table at `at` (it has grown at the end). Once enough
 * of these came, it is fitted again to the leaves of its parent bucket, at once if they are few, else by relay.
 */
static void refit(hint_zloc_t *z, struct sp *t, const zloc_where_t *at, uint64_t random)
{
    zloc_tab_t *sub = at->tab;
    uint64_t threshold = sub->nbuckets / 4 < 8 ? 8 : sub->nbuckets / 4;
    if (!at->parent || !count_bad(sub, random, threshold) || !building_trylock(z)) return;
    uint64_t      old    = SP_RD_ACQ(at->parent->entry[at->parent_bucket]);
    zloc_bucket_t target = bucket_of(at->parent, at->parent_bucket, old);
    if (hent_is_sub(old) && hent_sub_ptr(old) == sub && may_fit(z, &target))
        zloc_fit_bucket(z, t, target, sub->nbuckets / SP_ZLOC_BPL > SP_ZLOC_DEEPEN_CAP / 2);
    building_unlock(z);
}

/* ---- the slow path of hint_zloc_feedback (zloc.h): anything but a plain hit with no duty ---- */

void hint_zloc_feedback_slow(hint_zloc_t *z, struct sp *t, sp_key_t key, const hint_obs_t *obs)
{
    if (SP_RD(z->frozen)) return;
    int hit = obs->outcome == SP_OBS_HIT;
    if (SP_RD(z->duty) && (!hit || ++sampled_hits % SP_ZLOC_RELAY_EVERY == 0) && building_trylock(z)) {
        duty(z, t);
        building_unlock(z);
    }
    if (hit) return;                                        /* (a hit through an internal node: the entry names a recycled leaf) */
    zloc_tab_t *top = __atomic_load_n(&z->top, __ATOMIC_ACQUIRE);
    if (!top) return;

    int      side;
    uint64_t key_proj = zloc_proj_side(zloc_lens(top), key, &side), random = zloc_random(z);
    if (side) { outside_lens(z, t, top, obs, random); return; }
    if (key_proj >= top->base && ((key_proj - top->base) >> top->shift) >= top->nbuckets) { above_top(z, top, random); return; }

    zloc_where_t at;
    if (!locate(top, key_proj, &at)) return;
    uint64_t served = SP_RD_ACQ(at.tab->entry[at.bucket]);
    if (hent_is_seg(served)) {                              /* a segment (locate stops at one) */
        if (ZLOC_ON(SEGMENT)) refit_segment(z, t, &at, served, obs, random);
        return;
    }
    if (obs->leaf && !at.above && ZLOC_ON(REPAIR)) repair(z, t, top, &at, obs, key_proj);
    if (!bad_landing(obs)) return;
    if (at.above) { if (ZLOC_ON(REFIT)) refit(z, t, &at, random); }
    else if (ZLOC_ON(DEEPEN)) deepen(z, t, top, &at);
}
