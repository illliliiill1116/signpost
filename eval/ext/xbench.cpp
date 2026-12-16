/*
 * xbench.cpp -- signpost against external indexes on the same workload (eval/ext, make bench-ext).
 *
 *   xbench --index NAME --dir DIR [--threads 8,16] [--ycsb]
 *
 * DIR holds the files keys.c writes. The index loads DIR/load.bin single-threaded (timed), then answers
 * DIR/uniform.bin and DIR/zipf.bin on one thread and uniform.bin on each thread count (contiguous slices),
 * after a warm-up of a quarter of uniform.bin; then runs DIR/a.bin (YCSB workload A: half reads, half
 * updates) on one thread and on each thread count. Built twice: with -DXB_SIGNPOST against one
 * libsignpost.a (NAME is the hint model, for the report), else against IndexResearch's libindexes.so
 * (NAME: art, fb, btreeolc, stx, hot, masstree). Prints one TSV line: index, keys, load Mops, get Mops
 * (uniform, zipf, then per thread count), workload A Mops (1 thread, then per thread count), and the
 * resident memory the loaded index added (MB).
 *
 * --ycsb: YCSB's workloads instead (keys --ycsb ... --ycsb-a --ycsb-c --ycsb-e): after the load,
 * C (c.bin, reads), A (a.bin) and E (e.bin: scans of 1..100 keys, 5% inserts), each on one thread and
 * on each thread count; E's operations are cut in one part per run, so that every insert is of a new
 * key. One TSV line: index, keys, load, C per run, A per run, E per run (Mops), MB.
 *
 * The external indexes keep a pointer to a 16-byte key-value record per key (malloc'd at insert; an update
 * installs a new one), and a lookup reads the record. signpost does the same: the value it stores is a
 * pointer to such a record, which a lookup reads, so that both sides pay for the record and its memory. A
 * scan reads no records on either side (the external scans count TIDs; signpost copies key/pointer pairs).
 * Every binary links jemalloc, as IndexResearch does.
 *
 * --lat (with --ycsb): the time of every operation instead of the rates, as percentiles. The load is timed
 * insert by insert (one thread); then C, A and E run on one thread and on each thread count, as above,
 * with reads, updates, scans and inserts kept apart. A "timer" row times nothing on every thread at once:
 * the floor the clock and the machine (interrupts, the hypervisor) put under every other row. One TSV
 * line per phase and kind: index, phase, op, threads, count, then p50 p90 p99 p99.9 p99.99 max in ns.
 *
 * -DXB_ALEX / -DXB_LIPP: the concurrent learned indexes of GRE (ALEX+, LIPP+; GRE's src/competitor on the
 * include path), with the same records. Learned indexes are built from sorted keys: XB_BULK=f bulk-loads
 * the first f of load.bin (sorted) and inserts the rest one by one, and load is then the rate of those
 * inserts (of the bulk load when f = 1). ALEX+ does not start from empty (it hangs), so it needs f > 0.
 * LIPP+ has no range query: its E is left out (-). XB_NOE leaves E out for any index: ALEX+'s scans
 * livelock once keys have been inserted after its bulk load (range_scan_by_size retries on a leaf lock
 * that is never released), as ART-OLC's do on some data.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#if defined(XB_ALEX) || defined(XB_LIPP)
#define XB_LEARNED 1
#include <algorithm>
#include <atomic>
#include <iostream>
#include <sys/mman.h>
#ifdef XB_ALEX
#include "alexol/src/alex.h"
#else
#include "lippol/src/src/core/lipp.h"
#endif
#elif defined(XB_SIGNPOST)
#include "signpost.h"
#else
#include "index.h"
#endif

struct idx_t {
    virtual ~idx_t() {}
    virtual void put(uint64_t k, uint64_t v) = 0;
    virtual void upd(uint64_t k, uint64_t v) = 0;
    virtual bool get(uint64_t k, uint64_t &v) = 0;
    virtual int scan(uint64_t k, int n) = 0;
    virtual bool scans() { return true; }                                       /* has a range query */
    virtual bool bulk(const uint64_t *, size_t) { return false; }               /* sorted bulk load */
};

struct rec_t { uint64_t key, value; };
/* XB_POOL=n: the records (16 bytes, for every index) come from n made and touched before the load, so
 * that no page fault of the harness's own memory lands in a timed operation (--lat); past n, malloc again.
 * No index under test frees a record it replaces, so pool memory is never passed to free. */
static rec_t *pool;
static size_t pool_n;
static std::atomic<size_t> pool_at{0};
static void *rec_mem()
{
    size_t i = pool_n ? pool_at.fetch_add(1, std::memory_order_relaxed) : 0;
    return i < pool_n ? (void *)&pool[i] : malloc(sizeof(rec_t));
}
#if defined(XB_LEARNED) || defined(XB_SIGNPOST)         /* IndexResearch's indexes make theirs in kv() */
static rec_t *rec(uint64_t k, uint64_t v)
{
    rec_t *r = (rec_t *)rec_mem();
    r->key = k;
    r->value = v;
    return r;
}
#endif

#if XB_LEARNED
typedef std::pair<uint64_t, uint64_t> kv_t;
#ifdef XB_LIPP
/* LIPP+ keeps per-thread free lists indexed by omp_get_thread_num() (GRE runs it under OpenMP); these are
 * std::threads, so each gets its own number here (fewer than 1024 alive at once, as its arrays assume) */
extern "C" int omp_get_thread_num(void) noexcept
{
    static std::atomic<int> next{0};
    static thread_local int id = next.fetch_add(1) % 1024;
    return id;
}
#endif
struct learned_idx : idx_t {
#ifdef XB_ALEX
    alexol::Alex<uint64_t, uint64_t, alexol::AlexCompare, std::allocator<kv_t>, false> x;
    learned_idx() { x.set_max_model_node_size(1 << 24); x.set_max_data_node_size(1 << 19); }   /* GRE's settings */
    bool look(uint64_t k, uint64_t &p) { return x.get_payload(k, &p); }
    int scan(uint64_t k, int n) override {
        static thread_local kv_t buf[128];
        kv_t *out = buf;
        return x.range_scan_by_size(k, (uint32_t)n, out);
    }
#else
    lippolc::LIPP<uint64_t, uint64_t> x;
    bool look(uint64_t k, uint64_t &p) { return x.at(k, p); }
    int scan(uint64_t, int) override { return 0; }
    bool scans() override { return false; }
#endif
    void put(uint64_t k, uint64_t v) override { x.insert(k, (uint64_t)(uintptr_t)rec(k, v)); }
    void upd(uint64_t k, uint64_t v) override { x.update(k, (uint64_t)(uintptr_t)rec(k, v)); }
    bool get(uint64_t k, uint64_t &v) override {
        uint64_t p;
        if (!look(k, p)) return false;
        const rec_t *r = (const rec_t *)(uintptr_t)p;
        v = r->value;
        return r->key == k;
    }
    bool bulk(const uint64_t *keys, size_t n) override {
        size_t bytes = n * sizeof(kv_t);                    /* mmap'd: its pages leave the resident memory after */
        kv_t *kv = (kv_t *)mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (kv == MAP_FAILED) return false;
        for (size_t i = 0; i < n; i++) kv[i] = {keys[i], (uint64_t)(uintptr_t)rec(keys[i], keys[i])};
        std::sort(kv, kv + n, [](const kv_t &a, const kv_t &b) { return a.first < b.first; });
        x.bulk_load(kv, (int)n);
        munmap(kv, bytes);
        return true;
    }
};
static idx_t *make(const std::string &) { std::cout.rdbuf(nullptr); return new learned_idx; }   /* ALEX+ talks on cout */
#elif defined(XB_SIGNPOST)
struct sp_rec_idx : idx_t {                         /* the value is a pointer to a record */
    sp_t *t = sp_new(NULL, NULL);
    void put(uint64_t k, uint64_t v) override { sp_put_u64(t, k, (uint64_t)(uintptr_t)rec(k, v)); }
    void upd(uint64_t k, uint64_t v) override { sp_put_u64(t, k, (uint64_t)(uintptr_t)rec(k, v)); }
    bool get(uint64_t k, uint64_t &v) override {
        uint64_t p;
        if (sp_get_u64(t, k, &p) != 1) return false;
        const rec_t *r = (const rec_t *)(uintptr_t)p;
        v = r->value;
        return r->key == k;
    }
    int scan(uint64_t k, int n) override {
        static thread_local sp_kv_t buf[128];
        return (int)sp_scan_u64(t, k, buf, (size_t)n);
    }
};
/*
 * NAME ending in "+key": a tree with key_of, whose keys are read from the records (the record holds its key
 * big-endian, still 16 bytes), so it takes the leaf layout of byte-string keys (docs/leaf.md) on 8-byte keys.
 */
static sp_key_ref key_of(uint64_t val, void *) { return {&((const rec_t *)(uintptr_t)val)->key, 8}; }
struct sp_key_idx : idx_t {
    sp_t *t = sp_new(key_of, nullptr);
    void put(uint64_t k, uint64_t v) override {
        uint64_t be = __builtin_bswap64(k);
        sp_put(t, &be, 8, (uint64_t)(uintptr_t)rec(be, v), nullptr);
    }
    void upd(uint64_t k, uint64_t v) override { put(k, v); }
    bool get(uint64_t k, uint64_t &v) override {
        uint64_t be = __builtin_bswap64(k), p;
        if (sp_get(t, &be, 8, &p) != 1) return false;
        const rec_t *r = (const rec_t *)(uintptr_t)p;
        v = r->value;
        return r->key == be;
    }
    int scan(uint64_t k, int n) override {
        static thread_local uint64_t buf[128];
        uint64_t be = __builtin_bswap64(k);
        return (int)sp_scan(t, &be, 8, buf, (size_t)n);
    }
};
static idx_t *make(const std::string &n)
{
    if (n.size() > 4 && n.compare(n.size() - 4, 4, "+key") == 0) return new sp_key_idx;
    return new sp_rec_idx;
}
#else
struct ext_idx : idx_t {
    Index<uint64_t, uint64_t> *x;
    explicit ext_idx(INDEX_TYPE t) : x(IndexFactory<uint64_t, uint64_t>::get_index(t)) {}
    static Index<uint64_t, uint64_t>::KVType *kv(uint64_t k, uint64_t v)
    {
        static_assert(sizeof(Index<uint64_t, uint64_t>::KVType) == sizeof(rec_t), "a record is 16 bytes");
        auto *r = (Index<uint64_t, uint64_t>::KVType *)rec_mem();
        r->key = k;
        r->value = v;
        return r;
    }
    void put(uint64_t k, uint64_t v) override { x->insert(kv(k, v)); }
    void upd(uint64_t k, uint64_t v) override { x->update(kv(k, v)); }
    bool get(uint64_t k, uint64_t &v) override { return x->lookup(k, v); }
    int scan(uint64_t k, int n) override { return x->scan(k, n); }
};
static idx_t *make(const std::string &n)
{
    INDEX_TYPE t = n == "art" ? ARTOLC : n == "fb" ? FBTREE : n == "btreeolc" ? BTREEOLC : n == "stx" ? STXBTREE
                 : n == "hot" ? HOT : n == "masstree" ? MASSTREE : (INDEX_TYPE)-1;
    if ((int)t < 0) { fprintf(stderr, "unknown index %s\n", n.c_str()); exit(2); }
    return new ext_idx(t);
}
#endif

static std::vector<uint64_t> load(const std::string &path, bool optional = false)
{
    FILE *f = fopen(path.c_str(), "rb");
    uint64_t n;
    if (!f && optional) return {};
    if (!f || fread(&n, sizeof n, 1, f) != 1) { perror(path.c_str()); exit(2); }
    std::vector<uint64_t> v(n);
    if (fread(v.data(), sizeof(uint64_t), n, f) != n) { perror(path.c_str()); exit(2); }
    fclose(f);
    return v;
}

static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static double rss_mb()
{
    long pages = 0, res = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) { if (fscanf(f, "%ld %ld", &pages, &res) != 2) res = 0; fclose(f); }
    return (double)res * (double)sysconf(_SC_PAGESIZE) / 1048576.0;
}

static uint64_t sink;

/* q[from, to) on `threads` threads, contiguous slices; Mops */
static double reads(idx_t *ix, const std::vector<uint64_t> &q, size_t n, int threads)
{
    std::vector<std::thread> th;
    std::vector<uint64_t> found(threads);
    double t0 = now();
    for (int i = 0; i < threads; i++)
        th.emplace_back([&, i] {
            size_t a = n / threads * i, b = i == threads - 1 ? n : a + n / threads;
            uint64_t s = 0, v;
            for (size_t k = a; k < b; k++) s += ix->get(q[k], v) ? 1 : 0;
            found[i] = s;
        });
    for (auto &t : th) t.join();
    double dt = now() - t0;
    uint64_t hit = 0;
    for (auto f : found) hit += f;
    if (hit != n) fprintf(stderr, "xbench: %llu of %zu lookups missed\n", (unsigned long long)(n - hit), n);
    sink += hit;
    return (double)n / dt / 1e6;
}

#define UPDATE_BIT ((uint64_t)1 << 63)

/* --lat: per-thread histograms of nanoseconds, 16 sub-buckets per power of two (about 6% wide) */
struct lat_t {
    std::vector<uint64_t> b = std::vector<uint64_t>(64 * 16);
    uint64_t n = 0, max = 0;
    static unsigned at(uint64_t ns) {
        if (ns < 16) return (unsigned)ns;
        unsigned e = 63 - (unsigned)__builtin_clzll(ns);                /* >= 4 */
        return (e - 3) * 16 + (unsigned)((ns >> (e - 4)) & 15);
    }
    static uint64_t low(unsigned i) { return i < 16 ? i : (16 + (uint64_t)(i & 15)) << (i / 16 - 1); }
    void add(uint64_t ns) { b[at(ns)]++; n++; if (ns > max) max = ns; }
    void merge(const lat_t &o) { for (size_t i = 0; i < b.size(); i++) b[i] += o.b[i]; n += o.n; max = std::max(max, o.max); }
    uint64_t pct(double p) const {
        uint64_t want = (uint64_t)(p / 100 * (double)n), s = 0;
        for (unsigned i = 0; i < b.size(); i++) if ((s += b[i]) > want) return low(i);
        return max;
    }
};
static inline uint64_t ns_now() { return (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count(); }
static void lat_row(const std::string &name, const char *phase, const char *op, int threads, const lat_t &l)
{
    if (!l.n) return;
    printf("%s\t%s\t%s\t%d\t%llu", name.c_str(), phase, op, threads, (unsigned long long)l.n);
    for (double p : {50.0, 90.0, 99.0, 99.9, 99.99}) printf("\t%llu", (unsigned long long)l.pct(p));
    printf("\t%llu\n", (unsigned long long)l.max);
    fflush(stdout);
}
/* phase: 0 timer, 1 C, 2 A, 3 E; e[from, to) on `threads` threads, contiguous slices; one row per kind */
static void lat_run(idx_t *ix, const std::string &name, int phase, const std::vector<uint64_t> &e, size_t from, size_t to, int threads)
{
    static const char *ph[] = {"timer", "C", "A", "E"};
    std::vector<lat_t> l0(threads), l1(threads);                   /* reads or scans; updates or inserts */
    std::vector<std::thread> th;
    size_t n = to - from;
    for (int i = 0; i < threads; i++)
        th.emplace_back([&, i] {
            size_t lo = from + n / threads * i, hi = i == threads - 1 ? to : lo + n / threads;
            uint64_t s = 0, v;
            for (size_t k = lo; k < hi; k++) {
                uint64_t x = e[k], t0 = ns_now();
                bool w = phase != 1 && (x & UPDATE_BIT);
                if (phase == 0) s += x;
                else if (phase == 1) s += ix->get(x, v);
                else if (phase == 2) { if (w) ix->upd(x & ~UPDATE_BIT, k); else s += ix->get(x, v); }
                else if (w) ix->put(x & ~UPDATE_BIT, k);
                else s += (uint64_t)ix->scan(x & (((uint64_t)1 << 56) - 1), (int)(x >> 56));
                (w ? l1 : l0)[i].add(ns_now() - t0);
            }
            __atomic_fetch_add(&sink, s, __ATOMIC_RELAXED);
        });
    for (auto &t : th) t.join();
    lat_t a, b;
    for (int i = 0; i < threads; i++) { a.merge(l0[i]); b.merge(l1[i]); }
    static const char *op0[] = {"none", "read", "read", "scan"}, *op1[] = {"-", "-", "update", "insert"};
    lat_row(name, ph[phase], op0[phase], threads, a);
    lat_row(name, ph[phase], op1[phase], threads, b);
}

/* YCSB A: a[0, n) on `threads` threads, contiguous slices; Mops */
static double mixed(idx_t *ix, const std::vector<uint64_t> &a, int threads)
{
    std::vector<std::thread> th;
    size_t n = a.size();
    double t0 = now();
    for (int i = 0; i < threads; i++)
        th.emplace_back([&, i] {
            size_t lo = n / threads * i, hi = i == threads - 1 ? n : lo + n / threads;
            uint64_t s = 0, v;
            for (size_t k = lo; k < hi; k++) {
                uint64_t key = a[k] & ~UPDATE_BIT;
                if (a[k] & UPDATE_BIT) ix->upd(key, k);
                else s += ix->get(key, v);
            }
            __atomic_fetch_add(&sink, s, __ATOMIC_RELAXED);
        });
    for (auto &t : th) t.join();
    return (double)n / (now() - t0) / 1e6;
}

#define SCAN_SHIFT 56

/* YCSB E: e[from, to) on `threads` threads (a scan: key | len << 56; an insert: bit 63); Mops */
static double scans(idx_t *ix, const std::vector<uint64_t> &e, size_t from, size_t to, int threads)
{
    std::vector<std::thread> th;
    size_t n = to - from;
    double t0 = now();
    for (int i = 0; i < threads; i++)
        th.emplace_back([&, i] {
            size_t lo = from + n / threads * i, hi = i == threads - 1 ? to : lo + n / threads;
            uint64_t s = 0;
            for (size_t k = lo; k < hi; k++) {
                uint64_t x = e[k];
                if (x & UPDATE_BIT) ix->put(x & ~UPDATE_BIT, k);
                else s += (uint64_t)ix->scan(x & (((uint64_t)1 << SCAN_SHIFT) - 1), (int)(x >> SCAN_SHIFT));
            }
            __atomic_fetch_add(&sink, s, __ATOMIC_RELAXED);
        });
    for (auto &t : th) t.join();
    return (double)n / (now() - t0) / 1e6;
}

int main(int argc, char **argv)
{
    std::string name, dir;
    std::vector<int> ts = {8, 16};
    bool ycsb = false, lat = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--index") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) {
            ts.clear();
            for (char *p = argv[++i]; *p; ) { ts.push_back((int)strtol(p, &p, 10)); if (*p == ',') p++; }
        } else if (!strcmp(argv[i], "--ycsb")) ycsb = true;
        else if (!strcmp(argv[i], "--lat")) lat = true;
        else { fprintf(stderr, "usage: xbench --index NAME --dir DIR [--threads 8,16] [--ycsb [--lat]]\n"); return 2; }
    }
    auto keys = load(dir + "/load.bin");
    if (getenv("XB_POOL") && (pool_n = (size_t)atoll(getenv("XB_POOL")))) {
        pool = (rec_t *)malloc(pool_n * sizeof *pool);
        memset((void *)pool, 0, pool_n * sizeof *pool);
    }
    double m0 = rss_mb();
    idx_t *ix = make(name);
    double frac = getenv("XB_BULK") ? atof(getenv("XB_BULK")) : 0;   /* the share bulk-loaded (learned indexes) */
    size_t from = 0, nbulk = (size_t)(frac * (double)keys.size());
    double t0 = now();
    if (nbulk && ix->bulk(keys.data(), nbulk) && (from = nbulk) < keys.size()) t0 = now();
    lat_t ll;
    if (lat) for (size_t i = from; i < keys.size(); i++) { uint64_t a = ns_now(); ix->put(keys[i], keys[i]); ll.add(ns_now() - a); }
    else for (size_t i = from; i < keys.size(); i++) ix->put(keys[i], keys[i]);
    double loadm = (double)(from < keys.size() ? keys.size() - from : keys.size()) / (now() - t0) / 1e6;
    double mem = rss_mb() - m0;
    size_t nkeys = keys.size();
    std::vector<uint64_t>().swap(keys);                     /* 8 bytes a key: room for the runs at 100M */

    if (ycsb && lat) {
        auto qc = load(dir + "/c.bin"), qa = load(dir + "/a.bin"), qe = load(dir + "/e.bin");
        lat_row(name, "load", "insert", 1, ll);
        reads(ix, qc, qc.size() / 4, 1);                    /* warm-up, as below */
        std::vector<int> all = {1};
        all.insert(all.end(), ts.begin(), ts.end());
        for (int t : all) lat_run(ix, name, 0, qc, 0, qc.size(), t);
        for (int t : all) lat_run(ix, name, 1, qc, 0, qc.size(), t);
        for (int t : all) lat_run(ix, name, 2, qa, 0, qa.size(), t);
        size_t per = qe.size() / all.size();                /* one part per run: every insert of a new key */
        for (size_t i = 0; i < all.size(); i++)
            lat_run(ix, name, 3, qe, per * i, i + 1 == all.size() ? qe.size() : per * (i + 1), all[i]);
        return (int)(sink & 0);
    }
    if (ycsb) {
        auto qc = load(dir + "/c.bin"), qa = load(dir + "/a.bin"), qe = load(dir + "/e.bin");
        reads(ix, qc, qc.size() / 4, 1);                    /* warm-up (a model learns from it) */
        printf("%s\t%zu\t%.2f\t%.3f", name.c_str(), nkeys, loadm, reads(ix, qc, qc.size(), 1));
        for (int t : ts) printf("\t%.2f", reads(ix, qc, qc.size(), t));
        printf("\t%.3f", mixed(ix, qa, 1));
        for (int t : ts) printf("\t%.2f", mixed(ix, qa, t));
        size_t parts = 1 + ts.size(), per = qe.size() / parts;
        if (!ix->scans() || getenv("XB_NOE")) for (size_t i = 0; i < parts; i++) printf("\t-");   /* XB_NOE: indexes whose scans livelock after inserts */
        else {
            printf("\t%.3f", scans(ix, qe, 0, per, 1));
            for (size_t i = 0; i < ts.size(); i++) printf("\t%.2f", scans(ix, qe, per * (i + 1), i + 1 == ts.size() ? qe.size() : per * (i + 2), ts[i]));
        }
        printf("\t%.0f\n", mem);
        fflush(stdout);
        return (int)(sink & 0);
    }

    auto qu = load(dir + "/uniform.bin"), qz = load(dir + "/zipf.bin"), qa = load(dir + "/a.bin", true);
    reads(ix, qu, qu.size() / 4, 1);                        /* warm-up (a model learns from it) */
    double u1 = reads(ix, qu, qu.size(), 1);
    double z1 = reads(ix, qz, qz.size(), 1);
    printf("%s\t%zu\t%.2f\t%.3f\t%.3f", name.c_str(), nkeys, loadm, u1, z1);
    for (int t : ts) printf("\t%.2f", reads(ix, qu, qu.size(), t));
    printf("\t%.3f", qa.empty() ? 0.0 : mixed(ix, qa, 1));
    for (int t : ts) printf("\t%.2f", qa.empty() ? 0.0 : mixed(ix, qa, t));
    printf("\t%.0f\n", mem);
    fflush(stdout);
    return (int)(sink & 0);
}
