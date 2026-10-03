/*
 * workload.h -- key distributions, key pools and live sets for the hint
 * evaluation (eval.c). Everything is deterministic given the seed.
 *
 * A POOL is a sorted array of distinct keys drawn from a distribution. A scenario
 * decides which pool entries are in the tree (the LIVE set) and in which order
 * they come and go. Queries are sampled from the live set.
 */
#ifndef EVAL_WORKLOAD_H
#define EVAL_WORKLOAD_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "base/key.h"

/* ---- rng ---- */

typedef struct { uint64_t s; } rng_t;

static inline uint64_t rng_next(rng_t *r)
{
    uint64_t z = (r->s += 0x9E3779B97F4A7C15ull);       /* splitmix64 */
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static inline double rng_unit(rng_t *r) { return ((rng_next(r) >> 11) + 0.5) * (1.0 / 9007199254740992.0); }   /* (0,1) */

/* largest key a distribution may use */
#define EVAL_KR ((uint64_t)1 << 62)

/* ---- distributions ---- */

typedef enum {
    D_UNIFORM,      /* uniform over the key space */
    D_DENSE,        /* 1, 2, 3, ... */
    D_STRIDE,       /* every 1000th integer */
    D_CLUSTER,      /* 64 clusters with zipf weights and log-uniform widths */
    D_LOGUNI,       /* log-uniform: equally many keys per binade, so almost all keys are small */
    D_PARETO,       /* ascending, gaps ~ Pareto(0.6): dense runs separated by enormous voids */
    D_FRACTAL,      /* base-8 digits from {0,1,7}: a Cantor dust, clustered at every scale */
    D_TWOBLOCK,     /* two dense blocks, half the key space apart */
    D_TIMESTAMP,    /* ascending, gaps uniform in 1..200 */
    D_OUTLIER,      /* timestamps, but 1 key in 1000 lies far above them: the key range is ~2^20 times wider than the bulk */
    D_NDIST
} dist_t;

static inline const char *dist_name(dist_t d)
{
    static const char *n[] = {"uniform", "dense", "stride", "cluster", "loguni", "pareto", "fractal", "twoblock", "timestamp", "outlier"};
    return n[d];
}

typedef struct {
    double   center[64], width[64], cum[64];
} clusters_t;

static void clusters_init(clusters_t *c, rng_t *r)
{
    double tot = 0, lo = log((double)EVAL_KR / 17179869184.0), hi = log((double)EVAL_KR / 16384.0);
    for (int i = 0; i < 64; i++) {
        c->center[i] = (double)EVAL_KR * (0.05 + 0.9 * rng_unit(r));
        c->width[i]  = exp(lo + (hi - lo) * rng_unit(r));
        tot += 1.0 / (i + 1);
        c->cum[i] = tot;
    }
    for (int i = 0; i < 64; i++) c->cum[i] /= tot;
}

static uint64_t clamp_key(double x)
{
    if (!(x >= 1.0)) return 1;
    if (x >= (double)EVAL_KR) return EVAL_KR;
    return (uint64_t)x;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* one random candidate for the distributions that are drawn independently */
static uint64_t draw(dist_t d, rng_t *r, clusters_t *cl)
{
    switch (d) {
    case D_UNIFORM: return 1 + rng_next(r) % (EVAL_KR - 1);
    case D_CLUSTER: {
        double u = rng_unit(r);
        int c = 0;
        while (c < 63 && cl->cum[c] < u) c++;
        double mag = -cl->width[c] * log(rng_unit(r));
        return clamp_key(cl->center[c] + ((rng_next(r) & 1) ? mag : -mag));
    }
    case D_LOGUNI:  return clamp_key(exp2(rng_unit(r) * log2((double)EVAL_KR)));
    case D_FRACTAL: {
        /* digits from {0, 1, top}; 8^20 = 2^60 */
        enum { BASE = 8, DIGITS = 20 };
        uint64_t k = 0;
        for (int j = 0; j < DIGITS; j++) {
            double u = rng_unit(r);
            k = k * BASE + (u < 0.45 ? 0 : u < 0.55 ? 1 : BASE - 1);
        }
        return k ? k : 1;
    }
    default: return 1;
    }
}

/*
 * n distinct keys, sorted, in [1, EVAL_KR]. The sequential distributions are
 * built directly; the random ones are drawn, sorted, deduplicated, and thinned
 * uniformly at random when there are too many (which keeps the distribution).
 */
static uint64_t *pool_make(dist_t d, size_t n, rng_t *r)
{
    uint64_t *out = malloc(n * sizeof *out);
    clusters_t cl;
    clusters_init(&cl, r);
    switch (d) {
    case D_DENSE:     for (size_t i = 0; i < n; i++) out[i] = (uint64_t)(1 + i); return out;
    case D_STRIDE:    for (size_t i = 0; i < n; i++) out[i] = (uint64_t)(1 + 1000 * i); return out;
    case D_TWOBLOCK:
        for (size_t i = 0; i < n; i++) out[i] = (uint64_t)(i < n / 2 ? 1 + i : EVAL_KR / 2 + (i - n / 2));
        return out;
    case D_TIMESTAMP: {
        uint64_t k = 1000;
        for (size_t i = 0; i < n; i++) { k += 1 + rng_next(r) % 200; out[i] = (uint64_t)k; }
        return out;
    }
    case D_OUTLIER: {
        size_t m = n / 1000, bulk = n - m;
        uint64_t k = 1000;
        for (size_t i = 0; i < bulk; i++) { k += 1 + rng_next(r) % 200; out[i] = (uint64_t)k; }
        uint64_t *o = malloc((m + 1) * sizeof *o);
        for (size_t i = 0; i < m; i++) o[i] = EVAL_KR / 2 + rng_next(r) % (EVAL_KR / 2 - (uint64_t)m - 1);
        qsort(o, m, sizeof *o, cmp_u64);
        for (size_t i = 0; i < m; i++) {
            if (i && o[i] <= o[i - 1]) o[i] = o[i - 1] + 1;        /* distinct */
            out[bulk + i] = (uint64_t)o[i];
        }
        free(o);
        return out;
    }
    case D_PARETO: {
        /* gaps = u^(-1/alpha); rescale so that the largest key fits */
        double *g = malloc(n * sizeof *g), tot = 0;
        for (size_t i = 0; i < n; i++) { g[i] = pow(rng_unit(r), -1.0 / 0.6); tot += g[i]; }
        double scale = tot > (double)EVAL_KR / 4 ? ((double)EVAL_KR / 4) / tot : 1.0;
        uint64_t k = 0;
        for (size_t i = 0; i < n; i++) {
            uint64_t step = (uint64_t)(g[i] * scale);
            k += step ? step : 1;
            out[i] = (uint64_t)k;
        }
        free(g);
        return out;
    }
    default: break;
    }
    size_t have = 0, cap = n + n / 4 + 64;
    uint64_t *c = malloc(cap * sizeof *c);
    while (have < n) {
        size_t target = have ? (n - have) * 2 + 16 : cap, m = have;
        if (have + target > cap) { cap = have + target; c = realloc(c, cap * sizeof *c); }
        for (size_t i = 0; i < target; i++) c[m++] = draw(d, r, &cl);
        qsort(c, m, sizeof *c, cmp_u64);
        size_t u = 0;
        for (size_t i = 0; i < m; i++) if (!u || c[i] != c[u - 1]) c[u++] = c[i];
        have = u;
    }
    size_t need = n;                                        /* uniform thinning in sorted order */
    for (size_t i = 0, o = 0; i < have && o < n; i++) {
        if (rng_next(r) % (have - i) < need) { out[o++] = (uint64_t)c[i]; need--; }
    }
    free(c);
    return out;
}

/* ---- live set over a pool ---- */

typedef struct {
    uint64_t *key;        /* sorted pool */
    size_t    n;
    uint32_t *liv;        /* live pool indices, unordered */
    uint32_t *pos;        /* pos[i] = index of i in liv, or NONE */
    size_t    nlive;
    uint32_t *ins;        /* insertion log: pool indices in the order they were (re)inserted */
    size_t    nins;
} pool_t;

#define NONE_POS 0xFFFFFFFFu

static inline void pool_init(pool_t *p, uint64_t *keys, size_t n, size_t log_cap)
{
    p->key = keys; p->n = n; p->nlive = 0; p->nins = 0;
    p->liv = malloc(n * sizeof *p->liv);
    p->pos = malloc(n * sizeof *p->pos);
    p->ins = malloc(log_cap * sizeof *p->ins);
    for (size_t i = 0; i < n; i++) p->pos[i] = NONE_POS;
}
static inline void pool_free(pool_t *p) { free(p->key); free(p->liv); free(p->pos); free(p->ins); }
static int  pool_is_live(const pool_t *p, size_t i) { return p->pos[i] != NONE_POS; }
static inline void pool_add(pool_t *p, size_t i, size_t log_cap)
{
    p->pos[i] = (uint32_t)p->nlive;
    p->liv[p->nlive++] = (uint32_t)i;
    if (p->nins < log_cap) p->ins[p->nins++] = (uint32_t)i;
}
static inline void pool_del(pool_t *p, size_t i)
{
    uint32_t at = p->pos[i], last = p->liv[--p->nlive];
    p->liv[at] = last;
    p->pos[last] = at;
    p->pos[i] = NONE_POS;
}

/* a random permutation of 0..n-1 */
static uint32_t *perm_make(size_t n, rng_t *r)
{
    uint32_t *p = malloc(n * sizeof *p);
    for (size_t i = 0; i < n; i++) p[i] = (uint32_t)i;
    for (size_t i = n; i > 1; i--) { size_t j = rng_next(r) % i; uint32_t x = p[i - 1]; p[i - 1] = p[j]; p[j] = x; }
    return p;
}

/* ---- queries over the live set ---- */

typedef enum {
    Q_UNIFORM,   /* every live key equally likely */
    Q_ZIPF,      /* a fixed popular subset: P(rank r) ~ 1/r */
    Q_LATEST,    /* biased to recently inserted keys */
    Q_MIXED,     /* 60% zipf, 30% uniform, 10% absent keys (a live key + 1) */
} qmode_t;

static inline const char *qmode_name(qmode_t q)
{
    static const char *n[] = {"uniform", "zipf", "latest", "mixed"};
    return n[q];
}

/* the key to ask for; `live_only` is 1 when it is certain to exist */
static inline uint64_t query_key(pool_t *p, qmode_t q, rng_t *r)
{
    if (!p->nlive) return 1;
    if (q == Q_MIXED) {
        double u = rng_unit(r);
        if (u < 0.1) { uint64_t k = p->key[p->liv[rng_next(r) % p->nlive]] + 1; return k && k != UINT64_MAX ? k : 1; }
        q = u < 0.7 ? Q_ZIPF : Q_UNIFORM;
    }
    switch (q) {
    case Q_ZIPF: {
        size_t rank = (size_t)pow((double)p->nlive, rng_unit(r)) - 1;
        return p->key[p->liv[(rank * 0x9E3779B97F4A7C15ull >> 20) % p->nlive]];
    }
    case Q_LATEST:
        for (int tries = 0; tries < 8 && p->nins; tries++) {
            size_t w = p->nins < 1000 ? p->nins : p->nins / 100 + 1;
            double u = rng_unit(r);
            size_t back = (size_t)(u * u * u * (double)w);
            size_t i = p->ins[p->nins - 1 - back];
            if (pool_is_live(p, i)) return p->key[i];
        }
        /* fall through */
    default:
        return p->key[p->liv[rng_next(r) % p->nlive]];
    }
}

#endif
