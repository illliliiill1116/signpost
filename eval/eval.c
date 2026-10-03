/*
 * eval.c -- how good is a hint model? Deterministic, single-threaded scenarios
 * that drive the index through strict key distributions and update patterns
 * and report, per phase, how the hint landings turned out.
 *
 *   eval [--n N] [--quick] [--only substr] [--tsv file] [--seed S] [--dump dir]
 *
 * --dump writes, for each static scenario, the leaf fences and a sample of live keys as raw
 * little-endian uint64 files (eval/lab.py reads them): a place to try model ideas offline, fast.
 *
 * Needs SP_FEAT_METER=1 (the Makefile's `make eval` builds it so). The model is
 * whatever SP_HINT selects, so the same binary source compares models. See
 * README.md in this directory for what the columns mean and the standard a model
 * is held to.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <time.h>
#include "tree/tree.h"
#include "workload.h"
#include "cache.h"

#if !SP_FEAT_METER
#  error "eval needs -DSP_FEAT_METER=1"
#endif

/* ---- model name ---- */
#define STR_(x) #x
#define STR(x) STR_(x)
static const char *model_name(void) { return STR(SP_HINT_NAME); }

/* ---- phase accounting ---- */

typedef struct {
    sp_t      *t;
    rng_t      rng;
    pool_t     pool;
    size_t     n;                /* the scenario's size parameter */
    size_t     log_cap;
    FILE      *tsv;
    const char *dump_dir;
    const char *scen;
    int         klass;           /* 0 easy, 1 medium, 2 hard */
    struct timespec t0;
    hint_stats_t st0;
    uint64_t    ops;             /* operations since the phase began */
    int         failed;          /* this scenario missed its target in some phase */
} ctx_t;

/* what one dependent model load costs, in node visits: the tables are small and stay cached, tree nodes do not */
#define LOAD_WEIGHT 0.25

/*
 * ---- the cache model (cache.h) ----
 *
 * The machine: NCACHE caches, each a fixed fraction of the full-size index of the scenario
 * (CACHE_PERMILLE, in 1/1000), sized once per scenario from its key count and never resized, so
 * every model runs on the same machine and a model's own tables compete for it like everything
 * else. The full-size index is estimated from the node geometry: leaves FILL full, plus the
 * levels above them. Model tables are not part of the estimate (a bigger model must not buy
 * itself a bigger cache). Shrinking phases then read as small data on the same machine.
 */
#define NCACHE 3
static const unsigned CACHE_PERMILLE[NCACHE] = {2, 10, 40};      /* 0.2%, 1%, 4% of the index */
static const char *CACHE_NAME[NCACHE] = {"0.2", "1", "4"};
#define FILL 0.69                                                 /* leaf fill after random inserts */

static mlru_t   cache;
static int      measuring;
static uint64_t misses[NCACHE], dsteps[NCACHE];
static int      step_missed;          /* caches 0..step_missed-1 missed in the current step */

/*
 * A step is a dependent access (SP_TOUCH) together with the accesses issued alongside it
 * (SP_TOUCH_PAR); `steps` counts the steps that missed at least once, i.e. the misses the
 * operation waited for one after another. Misses count only while measuring; the caches are
 * fed all the time (loads and unmeasured operations warm them like anything else).
 */
static void step_close(void)
{
    if (measuring) for (int k = 0; k < step_missed; k++) dsteps[k]++;
    step_missed = 0;
}

static void touch(const void *p, size_t len, int par)
{
    uint64_t a = (uint64_t)(uintptr_t)p, first = a >> CACHE_LINE_SHIFT, last = (a + (len ? len : 1) - 1) >> CACHE_LINE_SHIFT;
    if (!par) step_close();
    for (uint64_t l = first; l <= last; l++) {
        int m = mlru_access(&cache, l);
        if (m > step_missed) step_missed = m;
        if (measuring) for (int k = 0; k < m; k++) misses[k]++;
    }
}

static double index_bytes(size_t keys)
{
    double per_leaf = (double)SP_CAP * FILL;
    double leaves = (double)keys / per_leaf + 1;
    return leaves * SP_NODE_SIZE * (1.0 + 1.0 / per_leaf);
}

static void cache_open(size_t keys)
{
    double b = index_bytes(keys);
    size_t lines[NCACHE];
    for (int i = 0; i < NCACHE; i++) lines[i] = (size_t)(b * CACHE_PERMILLE[i] / 1000.0) >> CACHE_LINE_SHIFT;
    mlru_init(&cache, NCACHE, lines);
    measuring = 0;
    step_missed = 0;
    sp_touch_fn = touch;
}

static void cache_close(void)
{
    sp_touch_fn = NULL;
    mlru_free(&cache);
}

static const double TARGET_NEAR[3] = {95.0, 85.0, 70.0};      /* get within one hop of the landing, percent */
static const char *KLASS[3] = {"easy", "medium", "hard"};

static double now_diff(struct timespec a, struct timespec b) { return (double)(b.tv_sec - a.tv_sec) + 1e-9 * (double)(b.tv_nsec - a.tv_nsec); }

static void ph_begin(ctx_t *c)
{
    memset(&c->t->meter, 0, sizeof c->t->meter);
    sp_touch_fn = NULL;
    hint_stats(&c->t->hint, &c->st0);
    sp_touch_fn = touch;
    step_close();
    memset(misses, 0, sizeof misses);
    memset(dsteps, 0, sizeof dsteps);
    measuring = 1;
    c->ops = 0;
    clock_gettime(CLOCK_MONOTONIC, &c->t0);
}

static uint64_t sum_outcomes(const sp_meter_t *m, int op_lo, int op_hi, int outcome)
{
    uint64_t s = 0;
    for (int op = op_lo; op <= op_hi; op++) s += m->outcome[op][outcome];
    return s;
}

static void ph_end(ctx_t *c, const char *phase)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double secs = now_diff(c->t0, t1);
    step_close();                                             /* the last step of the phase */
    double miss[NCACHE], dep[NCACHE];
    for (int i = 0; i < NCACHE; i++) {
        miss[i] = c->ops ? (double)misses[i] / (double)c->ops : 0;
        dep[i]  = c->ops ? (double)dsteps[i] / (double)c->ops : 0;
    }
    measuring = 0;
    sp_touch_fn = NULL;                                       /* the checks below must not disturb the caches */

    sp_stats_t st;
    char err[200];
    if (sp_check(c->t, &st, err, sizeof err)) { fprintf(stderr, "sp_check: %s\n", err); exit(2); }
    hint_stats_t hs;
    hint_stats(&c->t->hint, &hs);
    const sp_meter_t *m = &c->t->meter;
    double H = st.height;

    uint64_t g[5], w[5], all[5];
    for (int o = 0; o < 5; o++) {
        g[o] = sum_outcomes(m, SP_OP_GET, SP_OP_GET, o);
        w[o] = sum_outcomes(m, SP_OP_PUT, SP_OP_DEL, o);
        all[o] = g[o] + w[o];
    }
    uint64_t gn = 0, wn = 0, an = 0;
    for (int o = 0; o < 5; o++) { gn += g[o]; wn += w[o]; an += all[o]; }
    uint64_t g1 = m->hops[SP_OP_GET][1 <= SP_HINT_MAX_HOPS ? 1 : 0];
    uint64_t w1 = m->hops[SP_OP_PUT][1 <= SP_HINT_MAX_HOPS ? 1 : 0] + m->hops[SP_OP_DEL][1 <= SP_HINT_MAX_HOPS ? 1 : 0];

    double levelsum = 0;
    for (int op = 0; op < SP_OP_N; op++) levelsum += (double)m->levels[op];
    double hopsum = 0;
    for (int op = 0; op < SP_OP_N; op++)
        for (int k = 1; k <= SP_HINT_MAX_HOPS; k++) hopsum += (double)k * (double)m->hops[op][k];
    uint64_t landed = all[SP_OBS_HIT] + all[SP_OBS_WALKED];

    /* node visits per operation: a landing costs 1 + hops + levels gone down; everything else starts from the root (H levels),
       after wasting 1 visit on a rejected candidate or MAX_HOPS + 1 on one that was too far */
    double visits = 0;
    if (an) {
        visits = ((double)all[SP_OBS_HIT] + (double)all[SP_OBS_WALKED] + hopsum + levelsum +
                  (double)all[SP_OBS_NONE] * H + (double)all[SP_OBS_REJECTED] * (1.0 + H) +
                  (double)all[SP_OBS_FALLBACK] * (SP_HINT_MAX_HOPS + 1.0 + H)) / (double)an;
    }
    uint64_t loads = 0;
    for (int op = 0; op < SP_OP_N; op++) loads += m->loads[op];
    double avg_loads = an ? (double)loads / (double)an : 0;
    visits += LOAD_WEIGHT * avg_loads;
    double gain = visits > 0 ? H / visits : 0;
    double pc = 100.0;
#define PCT(x, n) ((n) ? pc * (double)(x) / (double)(n) : 0.0)
    /* hit / near are about the leaf the model named: landings from above the leaves are counted in `up` instead */
    uint64_t gh = m->up_hit[SP_OP_GET], wh = m->up_hit[SP_OP_PUT] + m->up_hit[SP_OP_DEL];
    uint64_t gu = m->up_near[SP_OP_GET], wu = m->up_near[SP_OP_PUT] + m->up_near[SP_OP_DEL];
    double g_hit = PCT(g[SP_OBS_HIT] - gh, gn), g_near = PCT(g[SP_OBS_HIT] + g1 - gu, gn);
    double g_miss = PCT(g[SP_OBS_NONE] + g[SP_OBS_REJECTED] + g[SP_OBS_FALLBACK], gn);
    double w_hit = PCT(w[SP_OBS_HIT] - wh, wn), w_near = PCT(w[SP_OBS_HIT] + w1 - wu, wn);
    double w_miss = PCT(w[SP_OBS_NONE] + w[SP_OBS_REJECTED] + w[SP_OBS_FALLBACK], wn);
    double avg_hops = landed ? hopsum / (double)landed : 0;
    double bpl = st.nodes[0] ? (double)hs.bytes / (double)st.nodes[0] : 0;
    uint64_t rebuilds = hs.rebuilds - c->st0.rebuilds, repairs = hs.repairs - c->st0.repairs;
    uint64_t up = 0;
    for (int op = 0; op < SP_OP_N; op++) up += m->up[op];
    double p_up = PCT(up, an);
    sp_touch_fn = touch;

    const char *verdict = "";
    if (gn >= 2000) {
        if (g_near + 1e-9 >= TARGET_NEAR[c->klass]) verdict = "ok";
        else { verdict = "BELOW"; c->failed = 1; }
    }
    printf("%-22s %-16s H=%u leaves=%-7zu | get %7llu hit %5.1f near %5.1f miss %5.1f | wr %7llu hit %5.1f near %5.1f miss %5.1f | hops %.2f loads %.2f visits %.2f gain %.2f | %5.1f B/leaf rb %llu rp %llu | %.2f Mops %s | up %.1f%% | misses/op (dependent)",
           c->scen, phase, st.height, st.nodes[0], (unsigned long long)gn, g_hit, g_near, g_miss, (unsigned long long)wn, w_hit, w_near,
           w_miss, avg_hops, avg_loads, visits, gain, bpl, (unsigned long long)rebuilds, (unsigned long long)repairs,
           secs > 0 ? (double)c->ops / secs / 1e6 : 0.0, verdict, p_up);
    for (int i = 0; i < NCACHE; i++) printf(" %s%%: %.2f (%.2f)", CACHE_NAME[i], miss[i], dep[i]);
    printf("\n");
    if (c->tsv)
        fprintf(c->tsv, "%s\t%s\t%s\t%u\t%zu\t%llu\t%.3f\t%.3f\t%.3f\t%llu\t%.3f\t%.3f\t%.3f\t%.4f\t%.4f\t%.4f\t%.4f\t%.2f\t%llu\t%llu\t%.3f\t%s\t%.3f",
                c->scen, phase, model_name(), st.height, st.nodes[0], (unsigned long long)gn, g_hit, g_near, g_miss,
                (unsigned long long)wn, w_hit, w_near, w_miss, avg_hops, avg_loads, visits, gain, bpl, (unsigned long long)rebuilds,
                (unsigned long long)repairs, secs > 0 ? (double)c->ops / secs / 1e6 : 0.0, KLASS[c->klass], p_up);
    if (c->tsv) {
        for (int i = 0; i < NCACHE; i++) fprintf(c->tsv, "\t%.4f\t%.4f", miss[i], dep[i]);
        fprintf(c->tsv, "\n");
    }
}

/* ---- operations ---- */

static void op_put(ctx_t *c, size_t i)
{
    if (!pool_is_live(&c->pool, i)) pool_add(&c->pool, i, c->log_cap);
    sp_put_u64(c->t, c->pool.key[i], i + 1);
    c->ops++;
}
static void op_del(ctx_t *c, size_t i)
{
    if (pool_is_live(&c->pool, i)) pool_del(&c->pool, i);
    sp_del_u64(c->t, c->pool.key[i]);
    c->ops++;
}
static void op_reads(ctx_t *c, size_t count, qmode_t q)
{
    for (size_t k = 0; k < count; k++) {
        sp_get_u64(c->t, query_key(&c->pool, q, &c->rng), NULL);
        c->ops++;
    }
}
static size_t reads_for(const ctx_t *c) { size_t r = c->n / 2; return r < 50000 ? 50000 : r > 400000 ? 400000 : r; }

/* ---- scenarios ---- */

typedef struct {
    const char *name;
    int         kind;
    dist_t      dist;
    qmode_t     q;
    int         klass;
} scen_t;

enum { K_STATIC, K_APPEND, K_GROW, K_SHRINK, K_HOLE, K_CHURN, K_WINDOW, K_DRIFT, K_SHIFT };

static void dump_static(ctx_t *c)
{
    if (!c->dump_dir) return;
    char path[512], name[128];
    snprintf(name, sizeof name, "%s", c->scen);
    for (char *q = name; *q; q++) if (*q == '/') *q = '_';
    size_t cap = c->n + 16;
    hint_fence_t *f = malloc(cap * sizeof *f);
    hint_snap_t snap;
    sp_touch_fn = NULL;
    sp_leaf_snapshot(c->t, f, cap, &snap);
    sp_touch_fn = touch;
    snprintf(path, sizeof path, "%s/%s.fences", c->dump_dir, name);
    FILE *o = fopen(path, "wb");
    if (!o) { perror(path); exit(2); }
    for (size_t i = 0; i < snap.n; i++) { uint64_t v = sp_key_u64(f[i].lo); fwrite(&v, 8, 1, o); }
    fclose(o);
    snprintf(path, sizeof path, "%s/%s.keys", c->dump_dir, name);
    o = fopen(path, "wb");
    for (size_t i = 0; i < 100000 && c->pool.nlive; i++) { uint64_t v = query_key(&c->pool, Q_UNIFORM, &c->rng); fwrite(&v, 8, 1, o); }
    fclose(o);
    free(f);
}

static void run_static(ctx_t *c, const scen_t *s, const uint32_t *perm)
{
    ph_begin(c);
    for (size_t k = 0; k < c->n; k++) op_put(c, perm[k]);
    ph_end(c, "load(random)");
    dump_static(c);
    ph_begin(c);
    op_reads(c, reads_for(c), s->q);
    ph_end(c, "read");
}

static void run_append(ctx_t *c, const scen_t *s)
{
    size_t q = c->n / 4, cur = 0;
    for (int ph = 0; ph < 4; ph++) {
        ph_begin(c);
        size_t r = reads_for(c) / 4;
        for (size_t k = 0; k < q; k++) {
            op_put(c, cur++);
            if (k % (q / (r ? r : 1) + 1) == 0) op_reads(c, 1, Q_LATEST);
        }
        op_reads(c, r / 2, Q_LATEST);
        op_reads(c, r / 2, s->q);
        char nm[32]; snprintf(nm, sizeof nm, "append to %d%%", (ph + 1) * 25);
        ph_end(c, nm);
    }
}

static void run_grow(ctx_t *c, const scen_t *s, const uint32_t *perm)
{
    size_t q = c->n / 4, cur = 0;
    for (int ph = 0; ph < 4; ph++) {
        ph_begin(c);
        size_t r = reads_for(c) / 4, every = q / (r ? r : 1) + 1;
        for (size_t k = 0; k < q; k++) {
            op_put(c, perm[cur++]);
            if (k % every == 0) op_reads(c, 1, s->q);
        }
        op_reads(c, r / 2, s->q);
        char nm[32]; snprintf(nm, sizeof nm, "grow to %d%%", (ph + 1) * 25);
        ph_end(c, nm);
    }
}

static void run_shrink(ctx_t *c, const scen_t *s, const uint32_t *perm)
{
    for (size_t k = 0; k < c->n; k++) op_put(c, perm[k]);
    static const double keep[3] = {0.5, 0.1, 0.01};
    size_t del = 0;
    for (int ph = 0; ph < 3; ph++) {
        ph_begin(c);
        size_t target = (size_t)((double)c->n * keep[ph]);
        while (c->pool.nlive > target) { op_del(c, perm[del++]); }
        op_reads(c, reads_for(c) / 2, s->q);
        char nm[32]; snprintf(nm, sizeof nm, "shrink to %g%%", keep[ph] * 100);
        ph_end(c, nm);
    }
}

static void run_hole(ctx_t *c, const scen_t *s, const uint32_t *perm)
{
    for (size_t k = 0; k < c->n; k++) op_put(c, perm[k]);
    size_t a = c->n * 3 / 10, b = c->n * 7 / 10;
    ph_begin(c);
    for (size_t i = a; i < b; i++) op_del(c, i);                  /* a contiguous key range */
    op_reads(c, reads_for(c) / 2, s->q);
    ph_end(c, "delete middle 40%");
    ph_begin(c);
    for (size_t k = 0; k < c->n; k++) if (perm[k] >= a && perm[k] < b) op_put(c, perm[k]);   /* refill, random order */
    op_reads(c, reads_for(c) / 2, s->q);
    ph_end(c, "refill");
}

static void run_churn(ctx_t *c, const scen_t *s, const uint32_t *perm)
{
    /* pool = 3n; n live; each step deletes a random live key and inserts a random dead one */
    size_t cur = 0;
    for (size_t k = 0; k < c->n; k++) op_put(c, perm[cur++]);
    for (int ph = 0; ph < 4; ph++) {
        ph_begin(c);
        size_t steps = c->n / 2, r = reads_for(c) / 4, every = steps / (r ? r : 1) + 1;
        for (size_t k = 0; k < steps; k++) {
            op_del(c, c->pool.liv[rng_next(&c->rng) % c->pool.nlive]);
            size_t i;
            do i = rng_next(&c->rng) % c->pool.n; while (pool_is_live(&c->pool, i));
            op_put(c, i);
            if (k % every == 0) op_reads(c, 1, s->q);
        }
        char nm[32]; snprintf(nm, sizeof nm, "churn round %d", ph + 1);
        ph_end(c, nm);
    }
}

static void run_window(ctx_t *c, const scen_t *s)
{
    /* a queue: append at the head, delete at the tail; the live set is a sliding window of n/4 keys */
    size_t win = c->n / 4, head = 0, tail = 0;
    for (; head < win; head++) op_put(c, head);
    for (int ph = 0; ph < 4; ph++) {
        ph_begin(c);
        size_t steps = c->n / 2, r = reads_for(c) / 4, every = steps / (r ? r : 1) + 1;
        for (size_t k = 0; k < steps; k++) {
            op_put(c, head++);
            op_del(c, tail++);
            if (k % every == 0) op_reads(c, 1, (k & 1) ? Q_LATEST : s->q);
        }
        char nm[32]; snprintf(nm, sizeof nm, "window step %d", ph + 1);
        ph_end(c, nm);
    }
}

static void run_drift(ctx_t *c, const scen_t *s, const uint32_t *perm)
{
    /* all traffic (reads, deletes, re-inserts) concentrates in a window of 2% of the keys that moves across the key space */
    for (size_t k = 0; k < c->n; k++) op_put(c, perm[k]);
    size_t wsz = c->n / 50 + 1;
    for (int ph = 0; ph < 5; ph++) {
        ph_begin(c);
        size_t lo = (c->n - wsz) * (size_t)ph / 4;
        for (size_t k = 0; k < c->n / 2; k++) {
            size_t i = lo + rng_next(&c->rng) % wsz;
            switch (k % 4) {
            case 0: case 1: sp_get_u64(c->t, c->pool.key[i], NULL); c->ops++; break;
            case 2: op_del(c, i); break;
            default: op_put(c, i); break;
            }
        }
        (void)s;
        char nm[32]; snprintf(nm, sizeof nm, "window at %d%%", ph * 25);
        ph_end(c, nm);
    }
}

static void run_shift(ctx_t *c, const scen_t *s, const uint32_t *perm)
{
    /* pool = [A: uniform in the lower quarter | B: clustered in the upper half]; A is loaded, then B arrives */
    size_t na = c->n, cur = 0;
    ph_begin(c);
    for (size_t k = 0; k < na; k++) op_put(c, perm[cur++]);
    op_reads(c, reads_for(c) / 2, s->q);
    ph_end(c, "load A");
    for (int ph = 0; ph < 2; ph++) {
        ph_begin(c);
        for (size_t k = 0; k < na / 2; k++) op_put(c, perm[cur++]);
        op_reads(c, reads_for(c) / 2, s->q);
        char nm[32]; snprintf(nm, sizeof nm, "add B %d%%", (ph + 1) * 50);
        ph_end(c, nm);
    }
}

static const scen_t SCENARIOS[] = {
    /* name              kind        dist          queries     class */
    {"static/uniform",   K_STATIC,  D_UNIFORM,    Q_UNIFORM,  0},
    {"static/dense",     K_STATIC,  D_DENSE,      Q_UNIFORM,  0},
    {"static/stride",    K_STATIC,  D_STRIDE,     Q_UNIFORM,  0},
    {"static/cluster",   K_STATIC,  D_CLUSTER,    Q_UNIFORM,  1},
    {"static/pareto",    K_STATIC,  D_PARETO,     Q_UNIFORM,  1},
    {"static/fractal",   K_STATIC,  D_FRACTAL,    Q_UNIFORM,  1},
    {"static/loguni",    K_STATIC,  D_LOGUNI,     Q_UNIFORM,  2},
    {"static/twoblock",  K_STATIC,  D_TWOBLOCK,   Q_UNIFORM,  2},
    {"zipf/uniform",     K_STATIC,  D_UNIFORM,    Q_ZIPF,     0},
    {"zipf/cluster",     K_STATIC,  D_CLUSTER,    Q_ZIPF,     1},
    {"mixed/cluster",    K_STATIC,  D_CLUSTER,    Q_MIXED,    1},
    {"append/timestamp", K_APPEND,  D_TIMESTAMP,  Q_UNIFORM,  0},
    {"append/dense",     K_APPEND,  D_DENSE,      Q_UNIFORM,  0},
    {"append/pareto",    K_APPEND,  D_PARETO,     Q_UNIFORM,  1},
    {"grow/uniform",     K_GROW,    D_UNIFORM,    Q_UNIFORM,  0},
    {"grow/cluster",     K_GROW,    D_CLUSTER,    Q_UNIFORM,  1},
    {"grow/loguni",      K_GROW,    D_LOGUNI,     Q_UNIFORM,  2},
    {"shrink/uniform",   K_SHRINK,  D_UNIFORM,    Q_UNIFORM,  0},
    {"shrink/cluster",   K_SHRINK,  D_CLUSTER,    Q_UNIFORM,  1},
    {"hole/uniform",     K_HOLE,    D_UNIFORM,    Q_UNIFORM,  0},
    {"churn/uniform",    K_CHURN,   D_UNIFORM,    Q_UNIFORM,  0},
    {"churn/cluster",    K_CHURN,   D_CLUSTER,    Q_UNIFORM,  1},
    {"churn/loguni",     K_CHURN,   D_LOGUNI,     Q_UNIFORM,  2},
    {"window/timestamp", K_WINDOW,  D_TIMESTAMP,  Q_UNIFORM,  0},
    {"window/dense",     K_WINDOW,  D_DENSE,      Q_UNIFORM,  0},
    {"drift/uniform",    K_DRIFT,   D_UNIFORM,    Q_UNIFORM,  0},
    {"drift/cluster",    K_DRIFT,   D_CLUSTER,    Q_UNIFORM,  1},
    {"shift/uniform>cl", K_SHIFT,   D_UNIFORM,    Q_UNIFORM,  2},
};
#define NSCEN (sizeof SCENARIOS / sizeof SCENARIOS[0])

static void run_scenario(const scen_t *s, size_t n, uint64_t seed, FILE *tsv, const char *dump_dir, int *failed)
{
    ctx_t c = {0};
    c.dump_dir = dump_dir;
    c.n = n; c.tsv = tsv; c.scen = s->name; c.klass = s->klass;
    c.rng.s = seed * 0x9E3779B97F4A7C15ull + (uint64_t)(s - SCENARIOS) * 7919 + 1;

    size_t pool_n = n;
    if (s->kind == K_CHURN) pool_n = 3 * n;
    if (s->kind == K_WINDOW) pool_n = n / 4 + 4 * (n / 2) + 16;
    if (s->kind == K_SHIFT)  pool_n = 2 * n;

    uint64_t *keys;
    if (s->kind == K_SHIFT) {                 /* A: uniform in the lower quarter, B: clustered in the upper half */
        keys = malloc(pool_n * sizeof *keys);
        rng_t ra = c.rng;
        uint64_t *a = pool_make(D_UNIFORM, n, &ra), *b = pool_make(D_CLUSTER, n, &ra);
        for (size_t i = 0; i < n; i++) keys[i] = (uint64_t)(1 + a[i] % (EVAL_KR / 4));
        for (size_t i = 0; i < n; i++) keys[n + i] = (uint64_t)(EVAL_KR / 2 + b[i] % (EVAL_KR / 2 - 1));
        qsort(keys, n, sizeof *keys, cmp_u64);
        free(a); free(b);
    } else {
        keys = pool_make(s->dist, pool_n, &c.rng);
    }
    c.log_cap = 8 * pool_n;
    pool_init(&c.pool, keys, pool_n, c.log_cap);
    cache_open(s->kind == K_SHIFT ? 2 * n : n);              /* the machine, sized for the full index */
    c.t = sp_new(NULL, NULL);

    size_t perm_n = s->kind == K_SHIFT ? 2 * n : pool_n;
    uint32_t *perm = perm_make(perm_n, &c.rng);
    if (s->kind == K_SHIFT) {                /* A first (random order), then B (random order) */
        uint32_t *pa = perm_make(n, &c.rng), *pb = perm_make(n, &c.rng);
        for (size_t i = 0; i < n; i++) { perm[i] = pa[i]; perm[n + i] = (uint32_t)(n + pb[i]); }
        free(pa); free(pb);
    }

    switch (s->kind) {
    case K_STATIC: run_static(&c, s, perm); break;
    case K_APPEND: run_append(&c, s); break;
    case K_GROW:   run_grow(&c, s, perm); break;
    case K_SHRINK: run_shrink(&c, s, perm); break;
    case K_HOLE:   run_hole(&c, s, perm); break;
    case K_CHURN:  run_churn(&c, s, perm); break;
    case K_WINDOW: run_window(&c, s); break;
    case K_DRIFT:  run_drift(&c, s, perm); break;
    case K_SHIFT:  run_shift(&c, s, perm); break;
    }
    if (c.failed) (*failed)++;
    free(perm);
    cache_close();
    sp_free(c.t);
    pool_free(&c.pool);
    ebr_quiesce();
}

int main(int argc, char **argv)
{
    size_t n = 400000;
    uint64_t seed = 1;
    const char *only = NULL, *tsv_path = NULL, *dump_dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--quick")) n = 50000;
        else if (!strcmp(argv[i], "--n") && i + 1 < argc) n = (size_t)atol(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) seed = (uint64_t)atol(argv[++i]);
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--tsv") && i + 1 < argc) tsv_path = argv[++i];
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump_dir = argv[++i];
        else { fprintf(stderr, "usage: eval [--n N] [--quick] [--seed S] [--only substr] [--tsv file] [--dump dir]\n"); return 2; }
    }
    FILE *tsv = NULL;
    if (tsv_path && !(tsv = fopen(tsv_path, "w"))) { perror(tsv_path); return 2; }
    if (tsv) fputs("scenario\tphase\tmodel\theight\tleaves\tget_n\tget_hit\tget_near\tget_miss\twr_n\twr_hit\twr_near\twr_miss\thops\tloads\tvisits\tgain\tbytes_per_leaf\trebuilds\trepairs\tmops\tclass\tup", tsv);
    if (tsv) {
        for (int i = 0; i < NCACHE; i++) fprintf(tsv, "\tmiss_%s\tstep_%s", CACHE_NAME[i], CACHE_NAME[i]);
        fputs("\n", tsv);
    }

    printf("model=%s key_bits=%d node_size=%d cap=%zu max_hops=%d n=%zu seed=%llu\n", model_name(), 64, SP_NODE_SIZE,
           (size_t)SP_CAP, SP_HINT_MAX_HOPS, n, (unsigned long long)seed);
    int ran = 0, failed = 0;
    for (size_t i = 0; i < NSCEN; i++) {
        if (only && !strstr(SCENARIOS[i].name, only)) continue;
        run_scenario(&SCENARIOS[i], n, seed, tsv, dump_dir, &failed);
        ran++;
    }
    printf("\n%d scenarios, %d below target (get within one hop: easy %.0f%%, medium %.0f%%, hard %.0f%%)\n", ran, failed,
           TARGET_NEAR[0], TARGET_NEAR[1], TARGET_NEAR[2]);
    if (tsv) fclose(tsv);
    return 0;
}
