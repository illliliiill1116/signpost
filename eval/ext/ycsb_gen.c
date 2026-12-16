/*
 * ycsb_gen.c -- the YCSB-style workload files behind the README's YCSB numbers (make bench-ycsb).
 *
 *   ycsb_gen OUTDIR NKEYS NOPS [THETA=0.99] [SEED=42]
 *
 * Writes into OUTDIR, one operation a line:
 *   load.dat   NKEYS "INSERT k" lines: the keys 1..NKEYS, shuffled
 *   run_a.dat  NOPS operations, half "READ k" and half "UPDATE k", k zipfian
 *   run_c.dat  NOPS "READ k", k zipfian
 *   run_e.dat  NOPS operations, 5% "INSERT k" of new keys (NKEYS+1, NKEYS+2, ...) and 95% "SCAN k len",
 *              k zipfian, len uniform in 1..100
 *
 * The skew is YCSB's zipfian generator (Gray et al.), without its scramble: rank r goes to the r-th key of
 * a fixed random permutation, so the popular keys are spread over the key space. The README's files are
 * `ycsb_gen DIR 100000000 32000000`. Built with another libm, a few lines may differ (3 of run_a's 32M
 * in one check), since pow() rounds differently at the edges.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

/* splitmix64: deterministic, seedable, good enough for workloads */
static uint64_t sm_state;
static inline uint64_t sm_next(void)
{
    uint64_t z = (sm_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
static inline double sm_double(void) /* uniform [0,1) */
{
    return (double)(sm_next() >> 11) * (1.0 / 9007199254740992.0);
}

/*
 * Gray et al. O(1)-per-sample zipfian over ranks [0, n), the same formula
 * as YCSB's ZipfianGenerator (without the scramble; we scatter the hot set
 * with an explicit key permutation instead).
 */
static double zeta_n, eta, alpha, theta_g;
static uint64_t zipf_n;

static void zipf_init(uint64_t n, double theta)
{
    zipf_n  = n;
    theta_g = theta;
    zeta_n  = 0.0;
    for (uint64_t i = 1; i <= n; i++)
        zeta_n += 1.0 / pow((double)i, theta);
    double zeta2 = 1.0 + 1.0 / pow(2.0, theta);
    alpha = 1.0 / (1.0 - theta);
    eta   = (1.0 - pow(2.0 / (double)n, 1.0 - theta)) / (1.0 - zeta2 / zeta_n);
}

static inline uint64_t zipf_rank(void)
{
    double u  = sm_double();
    double uz = u * zeta_n;
    if (uz < 1.0) return 0;
    if (uz < 1.0 + pow(0.5, theta_g)) return 1;
    uint64_t r = (uint64_t)((double)zipf_n * pow(eta * u - eta + 1.0, alpha));
    return r >= zipf_n ? zipf_n - 1 : r;
}

int main(int argc, char **argv)
{
    if (argc < 4)
    {
        fprintf(stderr, "usage: %s <outdir> <nkeys> <nops> [theta=0.99] [seed=42]\n", argv[0]);
        return 1;
    }
    const char *outdir = argv[1];
    uint64_t nkeys = strtoull(argv[2], NULL, 10);
    uint64_t nops  = strtoull(argv[3], NULL, 10);
    double   theta = argc > 4 ? atof(argv[4]) : 0.99;
    sm_state       = argc > 5 ? strtoull(argv[5], NULL, 10) : 42;

    char path[4096];
    uint64_t *keys = malloc(nkeys * sizeof(uint64_t));
    for (uint64_t i = 0; i < nkeys; i++) keys[i] = i + 1;
    for (uint64_t i = nkeys - 1; i > 0; i--) /* Fisher-Yates */
    {
        uint64_t j = sm_next() % (i + 1);
        uint64_t t = keys[i]; keys[i] = keys[j]; keys[j] = t;
    }

    snprintf(path, sizeof path, "%s/load.dat", outdir);
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return 1; }
    for (uint64_t i = 0; i < nkeys; i++)
        fprintf(f, "INSERT %llu\n", (unsigned long long)keys[i]);
    fclose(f);
    fprintf(stderr, "load.dat: %llu keys\n", (unsigned long long)nkeys);

    /* zipfian rank -> fixed random permutation, so the hot set is
     * scattered across the keyspace rather than clustered at low keys */
    uint64_t *hot = malloc(nkeys * sizeof(uint64_t));
    memcpy(hot, keys, nkeys * sizeof(uint64_t));

    zipf_init(nkeys, theta);

    const char *names[3] = {"run_a.dat", "run_c.dat", "run_e.dat"};
    for (int w = 0; w < 3; w++)
    {
        snprintf(path, sizeof path, "%s/%s", outdir, names[w]);
        f = fopen(path, "w");
        if (!f) { perror(path); return 1; }
        uint64_t new_key = nkeys;
        for (uint64_t i = 0; i < nops; i++)
        {
            uint64_t k = hot[zipf_rank()];
            switch (w)
            {
            case 0: /* A: 50R/50U */
                fprintf(f, "%s %llu\n", sm_double() < 0.5 ? "UPDATE" : "READ",
                        (unsigned long long)k);
                break;
            case 1: /* C: 100R */
                fprintf(f, "READ %llu\n", (unsigned long long)k);
                break;
            case 2: /* E: 5I/95S */
                if (sm_double() < 0.05)
                    fprintf(f, "INSERT %llu\n", (unsigned long long)++new_key);
                else
                    fprintf(f, "SCAN %llu %llu\n", (unsigned long long)k,
                            (unsigned long long)(sm_next() % 100 + 1));
                break;
            }
        }
        fclose(f);
        fprintf(stderr, "%s: %llu ops\n", names[w], (unsigned long long)nops);
    }

    free(keys);
    free(hot);
    return 0;
}
