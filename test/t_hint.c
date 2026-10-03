/*
 * L8: the hint interface.
 *
 * The contract is that results never depend on the model. This test drives a
 * random mix of put/get/del/scan against a plain array model (two trees at
 * once, so another tree's nodes are around to be proposed) and checks every
 * answer. Under SP_HINT=SP_HINT_CHAOS it also checks that the hostile model
 * really was hostile: every outcome class, including rejection, was reported.
 */
#include <stdlib.h>
#include <string.h>
#include "tree/tree.h"
#include "tree/walk.h"
#include "hint/models/dmap/dmap.h"
#include "hint/models/zoom/zoom.h"
#include "hint/models/zloc/zloc.h"
#include "test.h"

static uint64_t rnd(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

#define KEYS 6000
static uint64_t key_of(size_t i) { return (uint64_t)(5 * i + 2); }

typedef struct {
    sp_t    *t;
    uint8_t  present[KEYS];
    uint64_t val[KEYS];
} world_t;

static void step(world_t *w, uint64_t *s, int bias_del)
{
    size_t i = rnd(s) % KEYS;
    uint64_t key = key_of(i);
    switch (rnd(s) % 8) {
    case 0: case 1: case 2: {                              /* put */
        uint64_t v = rnd(s);
        if ((int)(rnd(s) % 100) < bias_del) goto del;
        int r = sp_put_u64(w->t, key, v);
        CHECK(r == !w->present[i], "put %zu returned %d", i, r);
        w->present[i] = 1; w->val[i] = v;
        break;
    }
    case 3: case 4: del: {
        int r = sp_del_u64(w->t, key);
        CHECK(r == w->present[i], "del %zu returned %d", i, r);
        w->present[i] = 0;
        break;
    }
    case 5: case 6: {                                      /* get */
        uint64_t v = 0;
        int r = sp_get_u64(w->t, key, &v);
        CHECK(r == w->present[i], "get %zu returned %d", i, r);
        if (r) CHECK(v == w->val[i], "get %zu value", i);
        break;
    }
    default: {                                             /* scan */
        sp_kv_t out[40];
        size_t max = 1 + rnd(s) % 40;
        size_t got = sp_scan_u64(w->t, key, out, max), g = 0;
        for (size_t j = i; j < KEYS && g < max; j++) {
            if (!w->present[j]) continue;
            CHECK(g < got && out[g].key == key_of(j) && out[g].val == w->val[j], "scan from %zu entry %zu", i, g);
            if (g >= got) return;
            g++;
        }
        CHECK(got == g, "scan from %zu: %zu entries, model %zu", i, got, g);
    }
    }
}

static void run(const char *phase, world_t *a, world_t *b, uint64_t *s, size_t steps, int bias_del)
{
    for (size_t k = 0; k < steps; k++) {
        step(a, s, bias_del);
        step(b, s, 100 - bias_del);                       /* the other tree moves the opposite way */
    }
    char err[200];
    sp_stats_t st; CHECK(sp_check(a->t, &st, err, sizeof err) == 0, "%s: %s", phase, err);
    printf("  %s: A keys=%zu leaves=%zu unlinked=%zu\n", phase, st.keys, st.nodes[0], st.unlinked);
    CHECK(sp_check(b->t, NULL, err, sizeof err) == 0, "%s: %s", phase, err);
#if SP_HINT == SP_HINT_DMAP
    /* the table is only rebuilt on request for now: rebuild between phases, so each phase runs on entries the
       previous phase's splits and unlinks have made stale */
    hint_dmap_build(&a->t->hint, a->t);
    hint_dmap_build(&b->t->hint, b->t);
#elif SP_HINT == SP_HINT_ZOOM
    hint_zoom_build(&a->t->hint, a->t);             /* same: rebuilt between phases, stale inside them */
    hint_zoom_build(&b->t->hint, b->t);
#elif SP_HINT == SP_HINT_ZLOC
    hint_zloc_build(&a->t->hint, a->t);
    hint_zloc_build(&b->t->hint, b->t);
#endif
}

/*
 * ---- the landing itself, on a quiescent tree: every node of every level, as a candidate ----
 *
 * For a candidate n on level l and a key that the node d steps to its right covers
 * (on the same level): within the hop budget the landing must end on exactly the
 * leaf a descent finds, report hops d and level l; beyond it, give up (FALLBACK).
 * A key below n->lo must be rejected.
 */
static size_t check_landing_from(sp_t *t)
{
    size_t tried = 0;
    ebr_enter();
    for (unsigned l = 0; l < t->height; l++) {
        for (node_t *n = t->head[l]; n; n = n->next) {
            node_t *m = n;
            for (unsigned d = 0; m && d <= SP_HINT_MAX_HOPS + 1; d++, m = m->next) {
                uint64_t probe[2] = {KU(m->lo) == 0 ? 1 : KU(m->lo),
                                     KU(m->hi) == UINT64_MAX ? KU(m->lo) + 1 : KU(m->hi) - 1};
                for (int p = 0; p < 2; p++) {
                    sp_key_t key = KK(probe[p]);
                    if (!sp_key_valid(key) || !node_covers(m, key)) continue;
                    node_t  *nd[SP_MAX_HEIGHT];
                    uint64_t nv[SP_MAX_HEIGHT], v = 0;
                    descend(t, key, nd, nv);
                    hint_obs_t o = {0};
                    node_t *got = land_from(t, key, n, &v, &o);
                    tried++;
                    if (d <= SP_HINT_MAX_HOPS) {
                        CHECK(got == nd[0] && v == nv[0], "level %u, %u steps right: landed on the wrong leaf", l, d);
                        CHECK(o.outcome == (d ? SP_OBS_WALKED : SP_OBS_HIT) && o.hops == d && o.level == l,
                              "level %u, %u steps right: outcome %u hops %u level %u", l, d, o.outcome, o.hops, o.level);
                    } else {
                        CHECK(!got && o.outcome == SP_OBS_FALLBACK, "level %u: beyond the hop budget", l);
                    }
                }
            }
            if (KU(n->lo) != 0 && sp_key_valid(KK(KU(n->lo) - 1))) {
                hint_obs_t o = {0};
                uint64_t v;
                CHECK(!land_from(t, KK(KU(n->lo) - 1), n, &v, &o) && o.outcome == SP_OBS_REJECTED,
                      "level %u: a candidate above the key was accepted", l);
            }
        }
    }
    ebr_exit();
    return tried;
}

/* ---- concurrent: disjoint key owners, hints shared by all threads of a tree ---- */

#define THREADS 6
typedef struct { sp_t *t; uint8_t pres[KEYS]; } cworld_t;

static void cworker(void *arg, int tid)
{
    cworld_t *w = arg;
    uint64_t s = 0x1234567ull * (uint64_t)(tid + 1);
    for (int op = 0; op < 60000; op++) {
        size_t r = rnd(&s) % KEYS;
        size_t i = r - r % THREADS + (size_t)tid;
        if (i >= KEYS) continue;
        int del_phase = (op / 10000) % 2 == 0;
        if ((int)(rnd(&s) % 100) < (del_phase ? 90 : 25)) {
            CHECK(sp_del_u64(w->t, key_of(i)) == w->pres[i], "c del %zu", i);
            w->pres[i] = 0;
        } else {
            CHECK(sp_put_u64(w->t, key_of(i), key_of(i) * 3) == !w->pres[i], "c put %zu", i);
            w->pres[i] = 1;
        }
        uint64_t v = 0;
        int g = sp_get_u64(w->t, key_of(i), &v);
        CHECK(g == w->pres[i] && (!g || v == key_of(i) * 3), "c get %zu", i);
    }
}

int main(void)
{
    printf("SP_HINT=%d SP_HINT_MAX_HOPS=%d SP_CAP=%zu\n", SP_HINT, SP_HINT_MAX_HOPS, (size_t)SP_CAP);
    uint64_t s = 0xC0FFEE;
    static world_t A, B;
    A.t = sp_new(NULL, NULL);
    B.t = sp_new(NULL, NULL);

    run("fill",  &A, &B, &s, 40000, 10);                   /* grow: many splits */
    printf("  landing from every node of A: %zu probes, height %u\n", check_landing_from(A.t), A.t->height);
    {
        /* ascending inserts leave nodes half full: a tree tall enough for several nodes on level 2 */
        sp_t *T = sp_new(NULL, NULL);
        for (uint64_t k = 1; k <= 2000000 && T->height < 4; k++) sp_put_u64(T, k * 7, k);   /* as many as the node size needs */
        for (uint64_t k = 1; k <= 20000; k++) sp_put_u64(T, k * 7 + 3, k);                    /* and a little more on top */
        CHECK(T->height >= 4, "the tree is too small to test landing from internal levels (height %u)", T->height);
        printf("  landing from every node of T: %zu probes, height %u\n", check_landing_from(T), T->height);
        sp_free(T);
    }
    for (size_t i = 1000; i < 4500; i++)                   /* a contiguous hole: whole leaves empty out and unlink */
        for (world_t *w = &A; w; w = w == &A ? &B : NULL) {
            int r = sp_del_u64(w->t, key_of(i));
            CHECK(r == w->present[i]);
            w->present[i] = 0;
        }
    run("hole",  &A, &B, &s, 10000, 10);
    run("drain", &A, &B, &s, 40000, 90);                   /* shrink: unlinks */
    run("mixed", &A, &B, &s, 40000, 50);

    static cworld_t C;
    for (int prefill = 0; prefill < 2; prefill++) {
        memset(&C, 0, sizeof C);
        C.t = sp_new(NULL, NULL);
        if (prefill) {                                     /* start full, with a table over it (dmap) */
            for (size_t i = 0; i < KEYS; i++) { sp_put_u64(C.t, key_of(i), key_of(i) * 3); C.pres[i] = 1; }
#if SP_HINT == SP_HINT_DMAP
            CHECK(hint_dmap_build(&C.t->hint, C.t) == 0);
#elif SP_HINT == SP_HINT_ZOOM
            CHECK(hint_zoom_build(&C.t->hint, C.t) == 0);
#elif SP_HINT == SP_HINT_ZLOC
            CHECK(hint_zloc_build(&C.t->hint, C.t) == 0);
#endif
        }
        test_parallel(THREADS, cworker, &C);
        char err[200];
        CHECK(sp_check(C.t, NULL, err, sizeof err) == 0, "concurrent: %s", err);
        for (size_t i = 0; i < KEYS; i++) CHECK(sp_get_u64(C.t, key_of(i), NULL) == C.pres[i], "final state of %zu", i);
        if (!prefill) sp_free(C.t);                        /* the second round's tree is kept for the checks below */
    }

#if SP_HINT == SP_HINT_CHAOS
    const char *names[] = {"none", "hit", "walked", "rejected", "fallback"};
    hint_chaos_t *h = &C.t->hint;
    for (int k = 0; k < 5; k++) {
        printf("  %-9s %llu\n", names[k], (unsigned long long)h->outcomes[k]);
        CHECK(h->outcomes[k] > 0, "the chaos model never produced outcome '%s'", names[k]);
    }
    printf("  splits=%llu unlinks=%llu\n", (unsigned long long)h->splits, (unsigned long long)h->unlinks);
    CHECK(h->splits > 0, "split events were not delivered");
    printf("  landed from above the leaves: %llu\n", (unsigned long long)h->landed_up);
    CHECK(h->landed_up > 0, "no landing started above the leaves");
    h = &A.t->hint;
    printf("  A: splits=%llu unlinks=%llu\n", (unsigned long long)h->splits, (unsigned long long)h->unlinks);
    CHECK(h->splits > 0 && h->unlinks > 0, "structure events were not delivered");
    CHECK(h->outcomes[SP_OBS_REJECTED] > 0 && h->outcomes[SP_OBS_HIT] > 0);
#elif SP_HINT == SP_HINT_NOP
    CHECK(hint_land(&A.t->hint, KK(12345)) == NULL, "the NOP model proposes nothing");
#endif
    sp_free(A.t); sp_free(B.t); sp_free(C.t);
    ebr_quiesce();
    mem_stats_t ms;
    mem_stats(&ms);
    CHECK(ms.live == 0, "%zu nodes not returned", ms.live);
    return TEST_DONE();
}
