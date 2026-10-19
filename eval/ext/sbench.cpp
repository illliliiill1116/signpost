/*
 * sbench.cpp -- signpost against external indexes on byte-string keys (eval/ext, make bench-str).
 *
 *   sbench --index NAME (--dist rand|prefix|mixed --len L | --file PATH) [--n N] [--threads 8,16] [--trace] [--lat]
 *          [--retire] [--load-threads T]
 *
 * The keys are generated here, from a fixed seed, so every index (one process each) sees the same keys in
 * the same order and the same operations. The generators are dataset-neutral shapes, nothing tuned to an
 * index or to a real dataset:
 *   rand    L bytes, each uniform in 1..255
 *   prefix  one shared random prefix of L/2 bytes, then L/2 random bytes (heads alike: the bytes past them decide)
 *   mixed   lengths uniform in [L/2, 3L/2], random bytes
 * or read from a file (--file: real keys, one a line; see file_keys).
 * Bytes are never 0, because HOT's string keys are NUL-terminated, and no key is a prefix of another
 * (ART-OLC needs that; the generated set is sorted and such keys dropped). Lengths stay <= 254 (HOT).
 *
 * N keys are made; 95% are loaded single-threaded in a random order (timed), the other 5% are what E inserts.
 * Then, as in xbench --ycsb: C (N gets of loaded keys, scrambled zipf 0.99) on one thread and on each
 * thread count, after a warm-up of N/4 of them; a uniform C on one thread; A (N operations, half gets and
 * half updates of zipf keys); E (N operations: 95% scans of 1..100 keys from a zipf key, 5% inserts of the
 * held-back keys, cut in one part per run). One TSV line: dist, len, index, keys, load, Cz1, Cu1, C per
 * thread count, A per run, E per run (Mops), and the resident memory the loaded index added (MB).
 *
 * Records: every index keeps a pointer to a malloc'd record {value, len, bytes, NUL} (IndexResearch's
 * KVPair<String, uint64_t>); signpost's key_of returns the record's bytes. A get reads the record's value.
 * An update installs a new record and, on both sides, leaks the old one (IndexResearch does no reclamation;
 * signpost would hand it to sp_retire). A scan counts results and reads no records.
 *
 * --retire: signpost's updates hand the record they replaced to sp_retire, which frees it after the grace
 * period, as a program using it must; the other indexes still leak (they have no reclamation of their own).
 * What that costs shows in A, the only runs with updates.
 *
 * --lat: also times every operation of the load and of the first C run (one thread) with the TSC (as
 * eval/bench.c --lat) and prints, to stderr, p50 / p99 / p99.9 / p99.99 in ns and the slowest in us: a
 * model's work in one go (a rebuild) shows in the slowest operation of the load, where the tree grows.
 *
 * --load-threads T: the load on T threads, each inserting one contiguous slice of the (random) load order
 * into the one index, so that inserts contend as they would under concurrent writers (default 1).
 */
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <x86intrin.h>

#ifdef XB_SIGNPOST
#include "signpost.h"
#else
#include "index.h"
#endif

/* the record, laid out as util::KVPair<String, uint64_t> */
struct srec_t {
    uint64_t value;
    int32_t  len;
    char     str[];
};
static srec_t *rec(const char *s, int len, uint64_t v)
{
    srec_t *r = (srec_t *)malloc(sizeof(srec_t) + len + 1);
    r->value = v;
    r->len = len;
    memcpy(r->str, s, len);
    r->str[len] = 0;
    return r;
}

/* a query key: as util::String (len, bytes, NUL) */
struct skey_t {
    int32_t len;
    char    str[];
};

struct idx_t {
    virtual ~idx_t() {}
    virtual void put(const skey_t *k, uint64_t v) = 0;
    virtual void upd(const skey_t *k, uint64_t v) = 0;
    virtual bool get(const skey_t *k, uint64_t &v) = 0;
    virtual int scan(const skey_t *k, int n) = 0;
};

#ifdef XB_SIGNPOST
static sp_key_ref key_of(uint64_t val, void *)
{
    const srec_t *r = (const srec_t *)(uintptr_t)val;
    return {r->str, (size_t)r->len};
}
static bool retire;
static void free_rec(uint64_t val) { free((void *)(uintptr_t)val); }
struct sp_str_idx : idx_t {
    sp_t *t = sp_new(key_of, nullptr);
    void put(const skey_t *k, uint64_t v) override { sp_put(t, k->str, k->len, (uint64_t)(uintptr_t)rec(k->str, k->len, v), nullptr); }
    void upd(const skey_t *k, uint64_t v) override {
        if (!retire) { put(k, v); return; }
        uint64_t old = 0;
        if (sp_put(t, k->str, k->len, (uint64_t)(uintptr_t)rec(k->str, k->len, v), &old) == 0) sp_retire(t, old, free_rec);
    }
    bool get(const skey_t *k, uint64_t &v) override {
        uint64_t p;
        if (sp_get(t, k->str, k->len, &p) != 1) return false;
        v = ((const srec_t *)(uintptr_t)p)->value;
        return true;
    }
    int scan(const skey_t *k, int n) override {
        static thread_local uint64_t buf[128];
        return (int)sp_scan(t, k->str, k->len, buf, (size_t)n);
    }
};
static idx_t *make(const std::string &) { return new sp_str_idx; }
#else
using util::String;
typedef Index<String, uint64_t> SIndex;
struct ext_idx : idx_t {
    SIndex *x;
    explicit ext_idx(INDEX_TYPE t) : x(IndexFactory<String, uint64_t>::get_index(t)) {}
    static SIndex::KVType *kv(const skey_t *k, uint64_t v) { return (SIndex::KVType *)rec(k->str, k->len, v); }
    static const String &s(const skey_t *k) { return *(const String *)k; }
    void put(const skey_t *k, uint64_t v) override { x->insert(kv(k, v)); }
    void upd(const skey_t *k, uint64_t v) override { x->update(kv(k, v)); }
    bool get(const skey_t *k, uint64_t &v) override { return x->lookup(s(k), v); }
    int scan(const skey_t *k, int n) override { return x->scan(s(k), n); }
};
static idx_t *make(const std::string &n)
{
    INDEX_TYPE t = n == "art" ? ARTOLC : n == "fb" ? FBTREE : n == "btreeolc" ? BTREEOLC : n == "stx" ? STXBTREE
                 : n == "hot" ? HOT : n == "masstree" ? MASSTREE : (INDEX_TYPE)-1;
    if ((int)t < 0) { fprintf(stderr, "unknown index %s\n", n.c_str()); exit(2); }
    return new ext_idx(t);
}
#endif

static_assert(sizeof(srec_t) == 16 && offsetof(srec_t, len) == 8, "record layout as KVPair<String, uint64_t>");

/* ---- keys ---- */

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint64_t rnd()
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}
static char rbyte() { return (char)(1 + rnd() % 255); }

/* every key in one arena, as skey_t at 4-aligned offsets */
struct pool_t {
    std::vector<char>     mem;
    std::vector<uint64_t> off;
    const skey_t *at(size_t i) const { return (const skey_t *)(mem.data() + off[i]); }
    size_t size() const { return off.size(); }
};

static int skey_cmp(const skey_t *a, const skey_t *b)
{
    int c = memcmp(a->str, b->str, (size_t)std::min(a->len, b->len));
    return c ? c : (a->len > b->len) - (a->len < b->len);
}

static pool_t make_keys(const std::string &dist, int L, size_t n)
{
    int lo = L, hi = L;
    if (dist == "mixed") lo = L / 2, hi = L + L / 2;
    else if (dist != "rand" && dist != "prefix") { fprintf(stderr, "unknown dist %s\n", dist.c_str()); exit(2); }
    if (lo < 1 || hi > 254) { fprintf(stderr, "lengths %d..%d: must be 1..254\n", lo, hi); exit(2); }
    std::vector<char> shared(L / 2);
    for (auto &c : shared) c = rbyte();

    pool_t p;
    p.mem.reserve(n * ((size_t)(lo + hi) / 2 + 8));
    std::vector<char> b(hi);
    for (size_t i = 0; i < n; i++) {
        int len = lo + (int)(rnd() % (uint64_t)(hi - lo + 1));
        int j = 0;
        if (dist == "prefix") for (; j < L / 2; j++) b[j] = shared[j];
        for (; j < len; j++) b[j] = rbyte();
        size_t o = p.mem.size();
        p.mem.resize(o + ((sizeof(int32_t) + len + 1 + 3) & ~(size_t)3));
        skey_t *k = (skey_t *)(p.mem.data() + o);
        k->len = len;
        memcpy(k->str, b.data(), len);
        k->str[len] = 0;
        p.off.push_back(o);
    }
    return p;
}

/* append key bytes b[0, len) to the pool */
static void pool_add(pool_t &p, const char *b, int len)
{
    size_t o = p.mem.size();
    p.mem.resize(o + ((sizeof(int32_t) + len + 1 + 3) & ~(size_t)3));
    skey_t *k = (skey_t *)(p.mem.data() + o);
    k->len = len;
    memcpy(k->str, b, len);
    k->str[len] = 0;
    p.off.push_back(o);
}

/*
 * --file: one key a line, as it is, plus a final byte 0x01 so that no key is a prefix of another (the order
 * is kept: 0x01 sorts below every byte a line can hold). Lines that are empty, longer than 253 bytes, or hold
 * a byte 0 or 1 are dropped. At most n distinct keys, a uniform sample (fixed seed) if the file has more.
 */
static pool_t file_keys(const std::string &path, size_t n)
{
    FILE *f = fopen(path.c_str(), "r");
    if (!f) { perror(path.c_str()); exit(2); }
    pool_t p;
    char  *line = nullptr;
    size_t cap = 0, dropped = 0;
    ssize_t got;
    while ((got = getline(&line, &cap, f)) > 0) {
        int len = (int)got;
        if (line[len - 1] == '\n') len--;
        bool ok = len >= 1 && len <= 253 && !memchr(line, 0, len) && !memchr(line, 1, len);
        if (!ok) { dropped++; continue; }
        line[len++] = 1;
        pool_add(p, line, len);
    }
    free(line);
    fclose(f);
    if (dropped) fprintf(stderr, "sbench: %zu lines of %s dropped\n", dropped, path.c_str());
    return p;
}

/* the pool's keys sorted, made distinct and prefix-free, then in a random order: at most n of them */
static pool_t finish_keys(pool_t p, size_t n)
{
    /* prefix-free and distinct: in sorted order a key that is a prefix of others comes right before one */
    std::vector<uint64_t> s = p.off;
    std::sort(s.begin(), s.end(), [&](uint64_t a, uint64_t b) {
        return skey_cmp((const skey_t *)(p.mem.data() + a), (const skey_t *)(p.mem.data() + b)) < 0;
    });
    std::vector<uint64_t> keep;
    keep.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        const skey_t *a = (const skey_t *)(p.mem.data() + s[i]);
        if (i + 1 < s.size()) {
            const skey_t *c = (const skey_t *)(p.mem.data() + s[i + 1]);
            if (a->len <= c->len && !memcmp(a->str, c->str, a->len)) continue;
        }
        keep.push_back(s[i]);
    }
    for (size_t i = keep.size(); i > 1; i--) std::swap(keep[i - 1], keep[rnd() % i]);    /* insertion order */
    if (keep.size() > n) keep.resize(n);                   /* a uniform sample of a file's keys */
    p.off.swap(keep);
    return p;
}

/* YCSB's scrambled zipfian (theta 0.99) over [0, n): popular items spread over the key order */
struct zipf_t {
    double theta = 0.99, zetan, alpha, eta;
    uint64_t n;
    explicit zipf_t(uint64_t n_) : n(n_)
    {
        double z = 0;
        for (uint64_t i = 1; i <= n; i++) z += 1.0 / pow((double)i, theta);
        zetan = z;
        double zeta2 = 1.0 + 1.0 / pow(2.0, theta);
        alpha = 1.0 / (1.0 - theta);
        eta = (1.0 - pow(2.0 / (double)n, 1.0 - theta)) / (1.0 - zeta2 / zetan);
    }
    uint64_t next()
    {
        double u = ((rnd() >> 11) + 0.5) / 9007199254740992.0, uz = u * zetan;
        uint64_t r = uz < 1.0 ? 0 : uz < 1.0 + pow(0.5, theta) ? 1 : (uint64_t)((double)n * pow(eta * u - eta + 1.0, alpha));
        if (r >= n) r = n - 1;
        uint64_t h = (r + 1) * 0xD6E8FEB86659FD93ull;
        h ^= h >> 32;
        return h % n;
    }
};

/* ---- latency (as eval/bench.c): log-linear histogram of TSC ticks ---- */

enum { HBUCKETS = 61 * 16 };
struct hist_t {
    uint64_t b[HBUCKETS] = {0}, n = 0, max = 0;
    static unsigned bucket(uint64_t c)
    {
        if (c < 32) return (unsigned)c;
        unsigned m = 63 - (unsigned)__builtin_clzll(c);
        return (m - 3) * 16 + (unsigned)((c >> (m - 4)) & 15);
    }
    static uint64_t value(unsigned b)
    {
        if (b < 32) return b;
        unsigned m = b / 16 + 3;
        return ((uint64_t)(16 + b % 16 + 1) << (m - 4)) - 1;
    }
    void add(uint64_t c) { b[bucket(c)]++; n++; if (c > max) max = c; }
    uint64_t pct(double p) const
    {
        uint64_t want = (uint64_t)(p * (double)n), cum = 0;
        if (want >= n) want = n ? n - 1 : 0;
        for (unsigned i = 0; i < HBUCKETS; i++) if ((cum += b[i]) > want) return value(i) < max ? value(i) : max;
        return max;
    }
    void print(const char *what, double tick_ns) const
    {
        fprintf(stderr, "sbench lat %-5s p50 %.0f  p99 %.0f  p99.9 %.0f  p99.99 %.0f ns  max %.1f us\n", what,
                pct(.5) * tick_ns, pct(.99) * tick_ns, pct(.999) * tick_ns, pct(.9999) * tick_ns, max * tick_ns / 1e3);
    }
};

/* ---- runs ---- */

static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static double rss_mb()
{
    long pages = 0, res = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) { if (fscanf(f, "%ld %ld", &pages, &res) != 2) res = 0; fclose(f); }
    return (double)res * (double)sysconf(_SC_PAGESIZE) / 1048576.0;
}

static uint64_t sink;
static bool     trace;
#define out(...) (printf(__VA_ARGS__), fflush(stdout))   /* column by column: a run that hangs keeps what it printed */                    /* --trace: each run's ops and threads to stderr as it starts */

/* ops[from, to) on `threads` threads, contiguous slices; f(index, op, sum) does one; Mops */
template<class F>
static double run(const std::vector<uint64_t> &ops, size_t from, size_t to, int threads, F f)
{
    std::vector<std::thread> th;
    size_t n = to - from;
    if (trace) fprintf(stderr, "sbench: [%zu, %zu) on %d\n", from, to, threads);
    double t0 = now();
    for (int i = 0; i < threads; i++)
        th.emplace_back([&, i] {
            size_t lo = from + n / threads * i, hi = i == threads - 1 ? to : lo + n / threads;
            uint64_t s = 0;
            for (size_t k = lo; k < hi; k++) f(k, ops[k], s);
            __atomic_fetch_add(&sink, s, __ATOMIC_RELAXED);
        });
    for (auto &t : th) t.join();
    return (double)n / (now() - t0) / 1e6;
}

#define OP_UPD  ((uint64_t)1 << 63)
#define OP_INS  ((uint64_t)1 << 62)
#define OP_LEN  48                        /* a scan: key index | length << 48 */

int main(int argc, char **argv)
{
    std::string name, dist = "rand", file;
    int L = 32;
    size_t N = 10000000;
    std::vector<int> ts = {8, 16};
    bool lat = false;
    int load_threads = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--index") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--dist") && i + 1 < argc) dist = argv[++i];
        else if (!strcmp(argv[i], "--len") && i + 1 < argc) L = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--file") && i + 1 < argc) file = argv[++i];
        else if (!strcmp(argv[i], "--n") && i + 1 < argc) N = strtoull(argv[++i], nullptr, 10);
        else if (!strcmp(argv[i], "--trace")) trace = true;
        else if (!strcmp(argv[i], "--lat")) lat = true;
        else if (!strcmp(argv[i], "--load-threads") && i + 1 < argc) load_threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--retire")) {
#ifdef XB_SIGNPOST
            retire = true;
#endif
        }
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) {
            ts.clear();
            for (char *p = argv[++i]; *p; ) { ts.push_back((int)strtol(p, &p, 10)); if (*p == ',') p++; }
        } else { fprintf(stderr, "usage: sbench --index NAME (--dist rand|prefix|mixed --len L | --file PATH) [--n N] [--threads 8,16] [--retire] [--load-threads T]\n"); return 2; }
    }

    pool_t P = finish_keys(file.empty() ? make_keys(dist, L, N) : file_keys(file, N), N);
    if (!file.empty()) {                                    /* the TSV's dist and len: the file's name, mean length */
        size_t bytes = 0;
        for (size_t i = 0; i < P.size(); i++) bytes += (size_t)P.at(i)->len;
        dist = file.substr(file.find_last_of('/') + 1);
        L = (int)(bytes / (P.size() ? P.size() : 1));
    }
    size_t nk = P.size(), nl = nk - nk / 20;            /* [0, nl) loaded, [nl, nk) inserted by E */
    zipf_t z(nl);
    std::vector<uint64_t> cz(N), cu(N), a(N), e(N);
    for (auto &x : cz) x = z.next();
    for (auto &x : cu) x = rnd() % nl;
    for (auto &x : a) x = z.next() | (rnd() & 1 ? OP_UPD : 0);
    size_t ins = nl;
    for (auto &x : e) x = rnd() % 20 == 0 && ins < nk ? ins++ | OP_INS : z.next() | (1 + rnd() % 100) << OP_LEN;

    double m0 = rss_mb();
    idx_t *ix = make(name);
    hist_t *hl = lat ? new hist_t : nullptr, *hc = lat ? new hist_t : nullptr;
    double t0 = now();
    uint64_t c0 = __rdtsc();
    if (lat) for (size_t i = 0; i < nl; i++) { uint64_t a = __rdtsc(); ix->put(P.at(i), i); hl->add(__rdtsc() - a); }
    else if (load_threads > 1) {
        std::vector<std::thread> th;
        for (int t = 0; t < load_threads; t++)
            th.emplace_back([&, t] {
                for (size_t i = nl * t / load_threads, e = nl * (t + 1) / load_threads; i < e; i++) ix->put(P.at(i), i);
            });
        for (auto &x : th) x.join();
    }
    else     for (size_t i = 0; i < nl; i++) ix->put(P.at(i), i);
    double loadm = (double)nl / (now() - t0) / 1e6;
    double tick_ns = (now() - t0) * 1e9 / (double)(__rdtsc() - c0);
    double mem = rss_mb() - m0;

    auto gets = [&](size_t, uint64_t op, uint64_t &s) { uint64_t v; s += ix->get(P.at(op), v); };
    auto mixed = [&](size_t k, uint64_t op, uint64_t &s) {
        uint64_t v;
        if (op & OP_UPD) ix->upd(P.at(op & ~OP_UPD), k);
        else s += ix->get(P.at(op), v);
    };
    auto scans = [&](size_t k, uint64_t op, uint64_t &s) {
        if (op & OP_INS) ix->put(P.at(op & ~OP_INS), k);
        else s += (uint64_t)ix->scan(P.at(op & (((uint64_t)1 << OP_LEN) - 1)), (int)(op >> OP_LEN));
    };

    run(cz, 0, N / 4, 1, gets);                          /* warm-up (a model learns from it) */
    uint64_t s0 = sink;
    double cz1;
    if (lat) {
        double t1 = now();
        uint64_t v, hit = 0;
        for (size_t k = 0; k < N; k++) { uint64_t a = __rdtsc(); hit += ix->get(P.at(cz[k]), v); hc->add(__rdtsc() - a); }
        cz1 = (double)N / (now() - t1) / 1e6;
        sink += hit;
        hl->print("load", tick_ns);
        hc->print("Cz1", tick_ns);
    } else {
        cz1 = run(cz, 0, N, 1, gets);
    }
    out("%s\t%d\t%s\t%zu\t%.2f\t%.3f", dist.c_str(), L, name.c_str(), nl, loadm, cz1);
    if (sink - s0 != N) fprintf(stderr, "sbench: %llu of %zu gets missed\n", (unsigned long long)(N - (sink - s0)), N);
    out("\t%.3f", run(cu, 0, N, 1, gets));
    for (int t : ts) out("\t%.2f", run(cz, 0, N, t, gets));
    out("\t%.3f", run(a, 0, N, 1, mixed));
    for (int t : ts) out("\t%.2f", run(a, 0, N, t, mixed));
    size_t parts = 1 + ts.size(), per = N / parts;
    out("\t%.3f", run(e, 0, per, 1, scans));
    for (size_t i = 0; i < ts.size(); i++) out("\t%.2f", run(e, per * (i + 1), i + 1 == ts.size() ? N : per * (i + 2), ts[i], scans));
    out("\t%.0f\n", mem);
    return (int)(sink & 0);
}
