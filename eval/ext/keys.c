/*
 * keys.c -- one workload, as files, for every index under test (eval/ext, make bench-ext): the same keys
 * in the same order and the same queries for signpost and the external indexes.
 *
 *   keys --dist uniform|cluster|loguni|... --n N --q R --out DIR
 *   keys --ycsb LOAD RUN --out DIR         (YCSB text files: "INSERT k" / "READ k" lines)
 *   keys --sosd FILE --n N --q R --out DIR (a SOSD dataset: uint64 count, then sorted uint64 keys)
 *
 *   keys ... --sorted                      (load.bin in ascending order: keys that arrive in order, as
 *                                           timestamps do; the queries are the same as without it)
 *   keys ... --ycsb-a RUN_A                (with --ycsb: the file's workload A for a.bin)
 *   keys ... --ycsb-c RUN_C --ycsb-e RUN_E (with --ycsb: c.bin, RUN_C's reads; e.bin, workload E: a scan
 *                                           is key | len << 56 (len <= 127), an insert has bit 63 set)
 *
 * Writes DIR/load.bin (the N keys in insertion order: a random permutation of the pool), DIR/uniform.bin
 * and DIR/zipf.bin (R lookups of loaded keys: every key equally likely; a fixed popular subset, P(rank r)
 * ~ 1/r), and DIR/a.bin (YCSB workload A: R operations, half reads and half updates of zipf keys; an update
 * has bit 63 set). Each file is a uint64 count followed by that many uint64 keys. --ycsb takes the keys of
 * LOAD and the READ keys of RUN as zipf.bin (the file's own skew) and draws uniform.bin from the loaded keys.
 *
 * --sosd takes N + R/20 distinct keys spread evenly over the dataset (every k-th, which keeps its shape),
 * loads N of them in random order and holds the rest back as E's inserts, and writes the files --ycsb does
 * too, after YCSB's workloads: c.bin (R zipf reads), a.bin, and e.bin (95% scans from a zipf key, of
 * 1..100 keys; 5% inserts). The files' flags take bit 63 and a scan's length bits 56..62, so keys that
 * reach 2^55 are shifted right until they fit (order kept; keys that become equal are merged), and the
 * shift is reported; when no more than one key in a million is at 2^54 or above (fb's 9 outliers), only
 * those are squeezed into [2^54, 2^55), in order, and the rest stay as they are. Keys are + 1 (key 0 is reserved in signpost).
 */
#include <stdio.h>
#include <string.h>
#include "workload.h"

static void put(const char *dir, const char *name, const uint64_t *k, uint64_t n)
{
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(&n, sizeof n, 1, f) != 1 || fwrite(k, sizeof *k, n, f) != n || fclose(f)) { perror(path); exit(2); }
}

#define UPDATE_BIT ((uint64_t)1 << 63)

/* the keys of the lines with this op ("READ", "INSERT"); op NULL: READ and UPDATE lines, updates marked */
static uint64_t *ycsb(const char *path, const char *op, uint64_t *n)
{
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(2); }
    size_t cap = 1 << 20;
    uint64_t *k = malloc(cap * sizeof *k);
    char word[32];
    unsigned long long v;
    *n = 0;
    while (fscanf(f, "%31s %llu", word, &v) == 2) {
        int upd = !op && !strcmp(word, "UPDATE");
        if (op ? strcmp(word, op) != 0 : !upd && strcmp(word, "READ")) continue;
        if (*n == cap) k = realloc(k, (cap *= 2) * sizeof *k);
        k[(*n)++] = (v + 1) | (upd ? UPDATE_BIT : 0);       /* key 0 is reserved in signpost */
    }
    fclose(f);
    return k;
}

#define SCAN_SHIFT 56

/* YCSB workload E: "SCAN k len" -> (k+1) | len << 56; "INSERT k" -> (k+1) | bit 63 */
static uint64_t *ycsb_e(const char *path, uint64_t *n)
{
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(2); }
    size_t cap = 1 << 20;
    uint64_t *k = malloc(cap * sizeof *k);
    char line[128], word[32];
    unsigned long long v, len;
    *n = 0;
    while (fgets(line, sizeof line, f)) {
        int c = sscanf(line, "%31s %llu %llu", word, &v, &len);
        uint64_t e;
        if (c >= 2 && !strcmp(word, "INSERT")) e = (v + 1) | UPDATE_BIT;
        else if (c == 3 && !strcmp(word, "SCAN")) {
            if (v + 1 >= (uint64_t)1 << SCAN_SHIFT || len > 127) { fprintf(stderr, "keys: scan does not fit: %s", line); exit(2); }
            e = (v + 1) | (uint64_t)len << SCAN_SHIFT;
        } else continue;
        if (*n == cap) k = realloc(k, (cap *= 2) * sizeof *k);
        k[(*n)++] = e;
    }
    fclose(f);
    return k;
}

/* a SOSD dataset's keys, distinct, shifted to fit the files (see above): *n of them, sorted */
static uint64_t *sosd(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint64_t cnt;
    if (!f || fread(&cnt, sizeof cnt, 1, f) != 1) { perror(path); exit(2); }
    uint64_t *k = malloc(cnt * sizeof *k);
    if (fread(k, sizeof *k, cnt, f) != cnt) { perror(path); exit(2); }
    fclose(f);
    /* a few outliers above the rest (fb: 9 of 200M at 2^54 and up): squeeze only them, into [2^54, 2^55) */
    const uint64_t lo = (uint64_t)1 << 54;
    size_t out = 0;
    while (out < cnt && k[cnt - 1 - out] >= lo) out++;
    unsigned sh = 0, osh = 0;
    if (out && out <= cnt / 1000000) while ((k[cnt - 1] - lo) >> osh >= lo - 1) osh++;
    else while (cnt && k[cnt - 1] >> sh >= ((uint64_t)1 << 55) - 1) sh++;
    size_t m = 0;
    for (size_t i = 0; i < cnt; i++) {
        uint64_t x = (osh && k[i] >= lo ? lo + ((k[i] - lo) >> osh) : k[i] >> sh) + 1;
        if (!m || x != k[m - 1]) k[m++] = x;
    }
    fprintf(stderr, "keys: %s: %llu keys, %zu distinct after a shift of %u (of the %zu at 2^54 and up: %u)\n", path,
            (unsigned long long)cnt, m, sh, osh ? out : 0, osh);
    *n = m;
    return k;
}

int main(int argc, char **argv)
{
    size_t n = 20000000, r = 20000000;
    dist_t dist = D_UNIFORM;
    const char *out = NULL, *sf = NULL, *yl = NULL, *yr = NULL, *ya = NULL, *yc = NULL, *ye = NULL;
    int sorted = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--sorted")) { sorted = 1; continue; }
        if (!strcmp(argv[i], "--n") && i + 1 < argc) n = (size_t)atol(argv[++i]);
        else if (!strcmp(argv[i], "--q") && i + 1 < argc) r = (size_t)atol(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--ycsb") && i + 2 < argc) { yl = argv[++i]; yr = argv[++i]; }
        else if (!strcmp(argv[i], "--sosd") && i + 1 < argc) sf = argv[++i];
        else if (!strcmp(argv[i], "--ycsb-a") && i + 1 < argc) ya = argv[++i];
        else if (!strcmp(argv[i], "--ycsb-c") && i + 1 < argc) yc = argv[++i];
        else if (!strcmp(argv[i], "--ycsb-e") && i + 1 < argc) ye = argv[++i];
        else if (!strcmp(argv[i], "--dist") && i + 1 < argc) {
            dist = D_NDIST;
            for (int d = 0; d < D_NDIST; d++) if (!strcmp(argv[i + 1], dist_name((dist_t)d))) dist = (dist_t)d;
            if (dist == D_NDIST) { fprintf(stderr, "unknown dist %s\n", argv[i + 1]); return 2; }
            i++;
        } else { fprintf(stderr, "usage: keys (--dist D --n N --q R | --sosd FILE --n N --q R | --ycsb LOAD RUN [--ycsb-a RUN_A]) --out DIR\n"); return 2; }
    }
    if (!out) { fprintf(stderr, "keys: --out DIR\n"); return 2; }
    rng_t rg = {12345};
    uint64_t *load, *q = malloc(r * sizeof *q), nl;
    if (yl) {
        load = ycsb(yl, "INSERT", &nl);
        uint64_t nz;
        uint64_t *z = ycsb(yr, "READ", &nz);
        put(out, "zipf.bin", z, nz);
        free(z);
        if (ya) {
            uint64_t na;
            uint64_t *a = ycsb(ya, NULL, &na);
            put(out, "a.bin", a, na);
            free(a);
        }
        if (yc) {
            uint64_t nc;
            uint64_t *c = ycsb(yc, "READ", &nc);
            put(out, "c.bin", c, nc);
            free(c);
        }
        if (ye) {
            uint64_t ne;
            uint64_t *e = ycsb_e(ye, &ne);
            put(out, "e.bin", e, ne);
            free(e);
        }
    } else if (sf) {
        size_t all, h = r / 20 + 1;
        uint64_t *ks = sosd(sf, &all);
        if (n + h > all) { fprintf(stderr, "keys: %s has %zu distinct keys, fewer than %zu\n", sf, all, n + h); return 2; }
        size_t m = n + h;
        uint64_t *pool = malloc(m * sizeof *pool);
        for (size_t i = 0; i < m; i++) pool[i] = ks[(size_t)((double)i * all / m)];    /* every k-th: still sorted, distinct */
        free(ks);
        uint32_t *perm = perm_make(m, &rg);                 /* first n: the load, in this order; the rest: E's inserts */
        nl = n;
        load = malloc(n * sizeof *load);
        for (size_t i = 0; i < n; i++) load[i] = pool[perm[i]];
        pool_t p;
        pool_init(&p, pool, m, 1);
        for (size_t i = 0; i < n; i++) pool_add(&p, perm[i], 1);
        for (size_t i = 0; i < r; i++) q[i] = query_key(&p, Q_ZIPF, &rg);
        put(out, "zipf.bin", q, r);
        put(out, "c.bin", q, r);
        for (size_t i = 0; i < r; i++) q[i] = query_key(&p, Q_ZIPF, &rg) | (rng_next(&rg) & 1 ? UPDATE_BIT : 0);
        put(out, "a.bin", q, r);
        for (size_t i = 0, j = n; i < r; i++)
            q[i] = rng_next(&rg) % 20 == 0 && j < m ? pool[perm[j++]] | UPDATE_BIT
                                                    : query_key(&p, Q_ZIPF, &rg) | (1 + rng_next(&rg) % 100) << SCAN_SHIFT;
        put(out, "e.bin", q, r);
        free(perm);
        pool_free(&p);
    } else {
        uint64_t *pool = pool_make(dist, n, &rg);
        uint32_t *perm = perm_make(n, &rg);
        nl = n;
        load = malloc(n * sizeof *load);
        for (size_t i = 0; i < n; i++) load[i] = (uint64_t)pool[perm[i]];
        pool_t p;
        pool_init(&p, pool, n, 1);
        for (size_t i = 0; i < n; i++) pool_add(&p, i, 1);
        for (size_t i = 0; i < r; i++) q[i] = (uint64_t)query_key(&p, Q_ZIPF, &rg);
        put(out, "zipf.bin", q, r);
        for (size_t i = 0; i < r; i++) q[i] = (uint64_t)query_key(&p, Q_ZIPF, &rg) | (rng_next(&rg) & 1 ? UPDATE_BIT : 0);
        put(out, "a.bin", q, r);
        free(perm);
        pool_free(&p);
    }
    for (size_t i = 0; i < r; i++) q[i] = load[rng_next(&rg) % nl];
    put(out, "uniform.bin", q, r);
    if (sorted) qsort(load, nl, sizeof *load, cmp_u64);
    put(out, "load.bin", load, nl);
    fprintf(stderr, "keys: %llu keys, %zu queries -> %s\n", (unsigned long long)nl, r, out);
    return 0;
}
