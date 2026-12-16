/*
 * alex_lost.cpp -- ALEX+ (GRE's concurrent ALEX, alexol) on keys that arrive in order, alone: bulk-load the
 * lower half of a key file, insert the upper half in ascending order, then look every key up.
 *
 *   g++ -std=c++17 -O3 -march=native -I$GRE eval/ext/alex_lost.cpp -o build/ext/alex_lost -lpthread -ltbb
 *   build/ext/alex_lost DIR/load.bin          (keys --sosd FILE --n N --q R --sorted --out DIR)
 *
 * With GRE's settings (as in xbench.cpp) every insert is accepted, yet keys are then not found: at 100M,
 * 1911963 of books, 2077 of osm_cellids, 420 of fb (eval/out/sosd-sorted-100M-2029b95.tsv).
 */
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <utility>
#include <vector>
#include "alexol/alex.h"

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: alex_lost LOAD.BIN\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    uint64_t n;
    if (!f || fread(&n, sizeof n, 1, f) != 1) { perror(argv[1]); return 2; }
    std::vector<uint64_t> k(n);
    if (fread(k.data(), sizeof k[0], n, f) != n) { perror(argv[1]); return 2; }
    for (size_t i = 1; i < n; i++) if (k[i] <= k[i - 1]) { fprintf(stderr, "alex_lost: keys not ascending\n"); return 2; }
    std::cout.rdbuf(nullptr);                                   /* ALEX+ talks on cout */
    alexol::Alex<uint64_t, uint64_t, alexol::AlexCompare, std::allocator<std::pair<uint64_t, uint64_t>>, false> x;
    x.set_max_model_node_size(1 << 24);
    x.set_max_data_node_size(1 << 19);
    size_t h = n / 2, refused = 0, lost_low = 0, lost_high = 0, wrong = 0;
    std::vector<std::pair<uint64_t, uint64_t>> kv(h);
    for (size_t i = 0; i < h; i++) kv[i] = {k[i], k[i]};
    x.bulk_load(kv.data(), (int)h);
    for (size_t i = h; i < n; i++) refused += !x.insert(k[i], k[i]);
    for (size_t i = 0; i < n; i++) {
        uint64_t p;
        if (!x.get_payload(k[i], &p)) (i < h ? lost_low : lost_high)++;
        else wrong += p != k[i];
    }
    printf("%s\t%llu keys\tinserts refused %zu\tnot found %zu (bulk-loaded %zu, inserted %zu)\twrong value %zu\n", argv[1],
           (unsigned long long)n, refused, lost_low + lost_high, lost_low, lost_high, wrong);
    return 0;
}
