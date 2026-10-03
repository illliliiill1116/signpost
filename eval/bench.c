/*
 * bench.c -- wall-clock throughput on a big tree, where inner nodes and leaves
 * no longer sit in cache. eval.c counts node visits; this checks that the
 * count means something (make bench).
 *
 *   bench [--n N] [--dist name] [--threads T] [--reads R] [--get1-only]
 *
 * Prints one TSV line: model, dist, n, leaves, load / 1-thread get / T-thread get /
 * T-thread 90% get + 10% update throughput in Mops, hint table bytes per leaf.
 * Must be built WITHOUT SP_FEAT_METER (the meter's atomics would distort it).
 *
 * Hardware counters (eval/perf.py): run under `perf stat --delay=-1 --control fifo:CTL,ACK` with
 * SP_PERF_CTL=CTL and SP_PERF_ACK=ACK in the environment, and the counters are enabled for the
 * 1-thread get phase only (`--reads` operations), not for loading the tree or the warm-up.
 * --get1-only skips the multi-threaded phases (their columns print as 0).
 *
 *   bench --scenario NAME [--n N] [--dist name] [--q uniform|zipf|latest|mixed] [--ops R] [--threads T] [--lat]
 *
 * One dynamic phase on a big tree, the only part that is timed and counted (the load before it is not).
 * The tree starts with N keys of the distribution (pool order: random), except append, grow and shift:
 *   read     R gets of live keys, query mode --q
 *   append   the pool's upper half is inserted in ascending order on top of the lower half; each insert
 *            is followed by a get biased to recent keys (R is ignored: N/2 inserts + N/2 gets)
 *   churn    R/4 steps of: delete a random live key, insert a random dead one (from a pool of 2N),
 *            two gets (query mode --q)
 *   window   a hot window of 2% of the pool, moving from the low end to the high end over the phase;
 *            R ops inside it: 80% gets of live window keys, 20% delete or re-insert of a window key
 *   grow     the tree starts with a random quarter of the pool; the other 3N/4 keys are inserted in random
 *            order, each followed by a get (query mode --q): the tree grows 4x, through the model's rebuilds
 *   shift    the tree starts with N uniform keys in the lowest quarter of the key space; they are deleted
 *            in random order while N keys of the distribution (in the upper half) are inserted, each step
 *            followed by a get: the whole key set moves, and what the model built for the old one must go
 * Prints one TSV line: model, scenario, dist, q, n, leaves, height, ops, Mops, B/leaf, rebuilds and
 * repairs of the model during the phase, threads, then the latency of one operation in ns at the
 * 50/99/99.9/99.99th percentile and its maximum in us (all 0 without --lat).
 *
 * --threads T replays the phase from T threads at once: the stream is cut into blocks of 256 operations,
 * dealt round robin, so the threads work on what is close in the stream (the same end of an append, the
 * same window) at the same time. Their order is not the stream's, so a get may miss a key another thread
 * has yet to insert; the tree is checked afterwards all the same. --lat times every operation with the
 * TSC (about 20 cycles more per operation, the same for every model) into a log-linear histogram (16
 * steps per power of two, so a percentile is exact to 1/16).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif
#include "tree/tree.h"
#include "workload.h"

#if SP_FEAT_METER
#  error "bench must be built without SP_FEAT_METER"
#endif

#define STR_(x) #x
#define STR(x) STR_(x)

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

typedef struct {
    sp_t     *t;
    uint64_t *keys;
    size_t    n, ops;
    int       update_pct;
    uint64_t  sink;
} job_t;

static void *worker(void *arg)
{
    job_t *j = arg;
    rng_t r = {(uint64_t)(uintptr_t)j * 0x9E3779B97F4A7C15ull + 7};
    uint64_t sum = 0;
    for (size_t k = 0; k < j->ops; k++) {
        uint64_t x = rng_next(&r);
        uint64_t key = j->keys[x % j->n];
        if (j->update_pct && (int)((x >> 40) % 100) < j->update_pct) {
            sp_put_u64(j->t, key, x);
        } else {
            uint64_t v = 0;
            sp_get_u64(j->t, key, &v);
            sum += v;
        }
    }
    j->sink = sum;
    return NULL;
}

/* perf stat --control: switch the counters on or off, and wait until perf has done it */
static void perf_ctl(const char *cmd)
{
    const char *ctl = getenv("SP_PERF_CTL"), *ack = getenv("SP_PERF_ACK");
    if (!ctl) return;
    FILE *f = fopen(ctl, "w");
    if (!f) { perror(ctl); exit(2); }
    fprintf(f, "%s\n", cmd);
    fclose(f);
    if (ack) {
        char buf[16];
        FILE *a = fopen(ack, "r");
        if (a) { if (!fgets(buf, sizeof buf, a)) buf[0] = 0; fclose(a); }
    }
}

static double run_threads(sp_t *t, uint64_t *keys, size_t n, int threads, size_t total_ops, int update_pct)
{
    pthread_t th[64];
    job_t job[64];
    if (threads > 64) threads = 64;
    for (int i = 0; i < threads; i++) job[i] = (job_t){t, keys, n, total_ops / (size_t)threads, update_pct, 0};
    double t0 = now();
    for (int i = 0; i < threads; i++) pthread_create(&th[i], NULL, worker, &job[i]);
    for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);
    double dt = now() - t0;
    return (double)(total_ops / (size_t)threads * (size_t)threads) / dt / 1e6;
}

/* ---- scenarios ---- */

/*
 * The operations of a scenario do not depend on what the tree answers, so the whole stream is generated
 * first (not timed: the live-set bookkeeping does random accesses into arrays as big as the tree, which
 * would be charged to the model otherwise) and then replayed from two sequential arrays.
 */
enum { OP_GET, OP_PUT, OP_DEL };

typedef struct {
    pool_t    pool;
    size_t    log_cap;
    rng_t     r;
    uint8_t  *kind;
    uint64_t *key;
    size_t    nops, cap;
} scen_t;

static void emit(scen_t *s, int kind, uint64_t key)
{
    if (s->nops == s->cap) {
        s->cap = s->cap ? 2 * s->cap : 1 << 20;
        s->kind = realloc(s->kind, s->cap);
        s->key  = realloc(s->key, s->cap * sizeof *s->key);
        if (!s->kind || !s->key) { perror("bench"); exit(2); }
    }
    s->kind[s->nops] = (uint8_t)kind;
    s->key[s->nops++] = key;
}
static void gen_put(scen_t *s, size_t i) { if (!pool_is_live(&s->pool, i)) pool_add(&s->pool, i, s->log_cap); emit(s, OP_PUT, s->pool.key[i]); }
static void gen_del(scen_t *s, size_t i) { if (pool_is_live(&s->pool, i)) pool_del(&s->pool, i); emit(s, OP_DEL, s->pool.key[i]); }

static inline uint64_t do_op(sp_t *t, int kind, uint64_t key)
{
    switch (kind) {
    case OP_GET: { uint64_t v = 0; sp_get_u64(t, key, &v); return v; }
    case OP_PUT: sp_put_u64(t, key, key); return 0;
    default:     sp_del_u64(t, key); return 0;
    }
}

static uint64_t replay(sp_t *t, const scen_t *s, size_t from, size_t to)
{
    uint64_t sum = 0;
    for (size_t k = from; k < to; k++) sum += do_op(t, s->kind[k], s->key[k]);
    return sum;
}

/* ---- latency ---- */

static inline uint64_t ticks(void)
{
#if defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return (uint64_t)(now() * 1e9);
#endif
}

/* log-linear: values below 32 exactly, above that 16 buckets per power of two */
enum { HBUCKETS = 61 * 16 };
typedef struct { uint64_t b[HBUCKETS], n, max; } hist_t;

static inline unsigned hbucket(uint64_t c)
{
    if (c < 32) return (unsigned)c;
    unsigned m = 63 - (unsigned)__builtin_clzll(c);
    return (m - 3) * 16 + (unsigned)((c >> (m - 4)) & 15);
}
static uint64_t hvalue(unsigned b)        /* the upper end of bucket b */
{
    if (b < 32) return b;
    unsigned m = b / 16 + 3;
    return ((uint64_t)(16 + b % 16 + 1) << (m - 4)) - 1;
}
static inline void hadd(hist_t *h, uint64_t c)
{
    h->b[hbucket(c)]++;
    h->n++;
    if (c > h->max) h->max = c;
}
static uint64_t hpct(const hist_t *h, double p)
{
    uint64_t want = (uint64_t)(p * (double)h->n), cum = 0;
    if (want >= h->n) want = h->n ? h->n - 1 : 0;
    for (unsigned b = 0; b < HBUCKETS; b++) if ((cum += h->b[b]) > want) return hvalue(b) < h->max ? hvalue(b) : h->max;
    return h->max;
}

/* ---- threaded replay ---- */

enum { BLK = 256 };

typedef struct {
    sp_t              *t;
    const scen_t      *s;
    size_t             from, to;
    int                id, threads, lat;
    hist_t            *h;
    pthread_barrier_t *bar;
    uint64_t           sink;
} rjob_t;

static void *replayer(void *arg)
{
    rjob_t *j = arg;
    uint64_t sum = 0;
    if (j->bar) pthread_barrier_wait(j->bar);
    for (size_t b = j->from + (size_t)j->id * BLK; b < j->to; b += (size_t)j->threads * BLK) {
        size_t e = b + BLK < j->to ? b + BLK : j->to;
        if (!j->lat) { sum += replay(j->t, j->s, b, e); continue; }
        for (size_t k = b; k < e; k++) {
            uint64_t c0 = ticks();
            sum += do_op(j->t, j->s->kind[k], j->s->key[k]);
            hadd(j->h, ticks() - c0);
        }
    }
    j->sink = sum;
    return NULL;
}

/* replays [from, to) on `threads` threads; returns the wall time, `h` gets every thread's latencies */
static double replay_threads(sp_t *t, const scen_t *s, size_t from, size_t to, int threads, int lat, hist_t *h, uint64_t *sink)
{
    enum { MAXT = 64 };
    if (threads > MAXT) threads = MAXT;
    if (threads < 1) threads = 1;
    pthread_t th[MAXT];
    rjob_t job[MAXT];
    hist_t *hs = lat ? calloc((size_t)threads, sizeof *hs) : NULL;
    pthread_barrier_t bar;
    if (threads > 1) pthread_barrier_init(&bar, NULL, (unsigned)threads + 1);
    for (int i = 0; i < threads; i++)
        job[i] = (rjob_t){t, s, from, to, i, threads, lat, hs ? &hs[i] : NULL, threads > 1 ? &bar : NULL, 0};
    double t0;
    if (threads == 1) {
        t0 = now();
        replayer(&job[0]);
    } else {
        for (int i = 0; i < threads; i++) pthread_create(&th[i], NULL, replayer, &job[i]);
        pthread_barrier_wait(&bar);
        t0 = now();
        for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);
        pthread_barrier_destroy(&bar);
    }
    double dt = now() - t0;
    for (int i = 0; i < threads; i++) {
        *sink += job[i].sink;
        if (!hs) continue;
        for (unsigned b = 0; b < HBUCKETS; b++) h->b[b] += hs[i].b[b];
        h->n += hs[i].n;
        if (hs[i].max > h->max) h->max = hs[i].max;
    }
    free(hs);
    return dt;
}

/* the shift pool: [0, n) uniform in the lowest quarter of the key space, [n, 2n) the distribution in the upper half */
static uint64_t *shift_pool(dist_t dist, size_t n, rng_t *r)
{
    uint64_t *keys = malloc(2 * n * sizeof *keys), *a = pool_make(D_UNIFORM, n, r), *b = pool_make(dist, n, r);
    uint64_t prev = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t k = 1 + (uint64_t)a[i] / 4;
        prev = keys[i] = (uint64_t)(k > prev ? k : prev + 1);
    }
    prev = EVAL_KR / 2;
    for (size_t i = 0; i < n; i++) {
        uint64_t k = EVAL_KR / 2 + (uint64_t)b[i] / 2;
        prev = keys[n + i] = (uint64_t)(k > prev ? k : prev + 1);
    }
    free(a);
    free(b);
    return keys;
}

static int scenario(const char *name, size_t n, dist_t dist, qmode_t q, size_t ops, int threads, int lat)
{
    scen_t s = {0};
    s.r.s = 12345;
    int churn = !strcmp(name, "churn"), append = !strcmp(name, "append"), window = !strcmp(name, "window");
    int grow = !strcmp(name, "grow"), shift = !strcmp(name, "shift");
    if (!churn && !append && !window && !grow && !shift && strcmp(name, "read")) { fprintf(stderr, "unknown scenario %s\n", name); return 2; }
    size_t pool_n = churn || shift ? 2 * n : n;
    s.log_cap = pool_n + ops + 16;
    pool_init(&s.pool, shift ? shift_pool(dist, n, &s.r) : pool_make(dist, pool_n, &s.r), pool_n, s.log_cap);

    /* the stream: the load, a warm-up of gets (the model learns), then the measured phase from `mark` */
    size_t start = append ? n / 2 : grow ? n / 4 : n;
    uint32_t *perm = NULL, *perm_b = NULL;
    if (append) {
        for (size_t i = 0; i < start; i++) gen_put(&s, i);
    } else {
        perm = perm_make(shift ? n : pool_n, &s.r);           /* shift: the order of A only */
        for (size_t k = 0; k < start; k++) gen_put(&s, perm[k]);
        for (size_t k = 0; k < ops / 4; k++) emit(&s, OP_GET, query_key(&s.pool, q, &s.r));
    }
    size_t mark = s.nops;
    if (grow) {
        for (size_t k = start; k < n; k++) {
            gen_put(&s, perm[k]);
            emit(&s, OP_GET, query_key(&s.pool, q, &s.r));
        }
    } else if (shift) {
        perm_b = perm_make(n, &s.r);
        uint32_t *perm_a = perm_make(n, &s.r);                /* deletes in an order of their own */
        for (size_t k = 0; k < n; k++) {
            gen_del(&s, perm_a[k]);
            gen_put(&s, n + perm_b[k]);
            emit(&s, OP_GET, query_key(&s.pool, q, &s.r));
        }
        free(perm_a);
    } else if (!strcmp(name, "read")) {
        for (size_t k = 0; k < ops; k++) emit(&s, OP_GET, query_key(&s.pool, q, &s.r));
    } else if (append) {
        for (size_t i = start; i < n; i++) {
            gen_put(&s, i);
            emit(&s, OP_GET, query_key(&s.pool, Q_LATEST, &s.r));
        }
    } else if (churn) {
        for (size_t k = 0; k < ops / 4; k++) {
            gen_del(&s, s.pool.liv[rng_next(&s.r) % s.pool.nlive]);
            size_t i;
            do i = rng_next(&s.r) % pool_n; while (pool_is_live(&s.pool, i));
            gen_put(&s, i);
            emit(&s, OP_GET, query_key(&s.pool, q, &s.r));
            emit(&s, OP_GET, query_key(&s.pool, q, &s.r));
        }
    } else {                                                  /* window */
        size_t w = pool_n / 50 + 1;
        for (size_t k = 0; k < ops; k++) {
            size_t lo = (size_t)((double)(pool_n - w) * (double)k / (double)ops);
            size_t i = lo + rng_next(&s.r) % w;
            uint64_t u = rng_next(&s.r) % 100;
            if (u < 80) emit(&s, OP_GET, s.pool.key[i]);
            else if (pool_is_live(&s.pool, i)) gen_del(&s, i);
            else gen_put(&s, i);
        }
    }
    free(perm);
    free(perm_b);
    pool_free(&s.pool);

    sp_t *t = sp_new(NULL, NULL);
    uint64_t sink = replay(t, &s, 0, mark);                   /* load and warm-up: not timed */
    hint_stats_t h0, h1;
    hint_stats(&t->hint, &h0);
    hist_t *h = calloc(1, sizeof *h);
    perf_ctl("enable");
    uint64_t c0 = ticks();
    double dt = replay_threads(t, &s, mark, s.nops, threads, lat, h, &sink);
    double ghz = (double)(ticks() - c0) / dt / 1e9;           /* ticks per ns */
    perf_ctl("disable");
    hint_stats(&t->hint, &h1);
    size_t done = s.nops - mark;

    sp_stats_t st;
    char err[200];
    if (sp_check(t, &st, err, sizeof err)) { fprintf(stderr, "sp_check: %s\n", err); return 1; }
    printf("%s\t%s\t%s\t%s\t%zu\t%zu\t%u\t%zu\t%.3f\t%.1f\t%llu\t%llu\t%d\t%.0f\t%.0f\t%.0f\t%.0f\t%.1f\n", STR(SP_HINT_NAME), name,
           dist_name(dist), qmode_name(q), n, st.nodes[0], st.height, done, (double)done / dt / 1e6,
           st.nodes[0] ? (double)h1.bytes / (double)st.nodes[0] : 0.0,
           (unsigned long long)(h1.rebuilds - h0.rebuilds), (unsigned long long)(h1.repairs - h0.repairs), threads,
           (double)hpct(h, 0.5) / ghz, (double)hpct(h, 0.99) / ghz, (double)hpct(h, 0.999) / ghz, (double)hpct(h, 0.9999) / ghz,
           (double)h->max / ghz / 1e3);
    fflush(stdout);
    free(h);
    free(s.kind);
    free(s.key);
    return (int)(sink & 0);
}

int main(int argc, char **argv)
{
    size_t n = 10000000, reads = 0;
    int threads = 0, get1_only = 0, lat = 0;
    dist_t dist = D_UNIFORM;
    qmode_t q = Q_UNIFORM;
    const char *scen = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--n") && i + 1 < argc) n = (size_t)atol(argv[++i]);
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reads") && i + 1 < argc) reads = (size_t)atol(argv[++i]);
        else if (!strcmp(argv[i], "--get1-only")) get1_only = 1;
        else if (!strcmp(argv[i], "--lat")) lat = 1;
        else if (!strcmp(argv[i], "--scenario") && i + 1 < argc) scen = argv[++i];
        else if (!strcmp(argv[i], "--ops") && i + 1 < argc) reads = (size_t)atol(argv[++i]);
        else if (!strcmp(argv[i], "--q") && i + 1 < argc) {
            const char *v = argv[++i];
            q = !strcmp(v, "zipf") ? Q_ZIPF : !strcmp(v, "latest") ? Q_LATEST : !strcmp(v, "mixed") ? Q_MIXED : Q_UNIFORM;
        }
        else if (!strcmp(argv[i], "--dist") && i + 1 < argc) {
            dist = D_NDIST;
            for (int d = 0; d < D_NDIST; d++) if (!strcmp(argv[i + 1], dist_name((dist_t)d))) dist = (dist_t)d;
            if (dist == D_NDIST) { fprintf(stderr, "unknown dist %s\n", argv[i + 1]); return 2; }
            i++;
        } else {
            fprintf(stderr, "usage: bench [--n N] [--dist name] [--threads T] [--reads R] [--get1-only]\n"
                            "       bench --scenario read|append|churn|window|grow|shift [--n N] [--dist name] [--q mode] [--ops R]\n"
                            "             [--threads T] [--lat]\n");
            return 2;
        }
    }
    if (!reads) reads = n < 20000000 ? 20000000 : n;
    if (scen) return scenario(scen, n, dist, q, reads, threads ? threads : 1, lat);
    if (!threads) threads = 8;

    rng_t r = {12345};
    uint64_t *keys = pool_make(dist, n, &r);
    uint32_t *order = perm_make(n, &r);

    sp_t *t = sp_new(NULL, NULL);
    double t0 = now();
    for (size_t i = 0; i < n; i++) sp_put_u64(t, keys[order[i]], order[i] + 1);
    double load = (double)n / (now() - t0) / 1e6;
    free(order);

    sp_stats_t st;
    char err[200];
    if (sp_check(t, &st, err, sizeof err)) { fprintf(stderr, "sp_check: %s\n", err); return 1; }

    run_threads(t, keys, n, 1, reads / 4, 0);                 /* warm-up: let the model learn from feedback */
    perf_ctl("enable");
    double get1 = run_threads(t, keys, n, 1, reads, 0);
    perf_ctl("disable");
    double getT = get1_only ? 0 : run_threads(t, keys, n, threads, reads, 0);
    double mixT = get1_only ? 0 : run_threads(t, keys, n, threads, reads, 10);

    hint_stats_t hs;
    hint_stats(&t->hint, &hs);
    printf("%s\t%s\t%zu\t%zu\t%u\t%.2f\t%.2f\t%.2f\t%.2f\t%.1f\n", STR(SP_HINT_NAME), dist_name(dist), n, st.nodes[0], st.height, load,
           get1, getT, mixT, st.nodes[0] ? (double)hs.bytes / (double)st.nodes[0] : 0.0);
    fflush(stdout);
    return 0;
}
