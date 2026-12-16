# Results on a two-socket server

Bare metal, measured on 2026-12-16. The four tables at the top are commit 6667f9e; `update-lock/` compares that
code with the update lock (docs/leaf.md).

| | |
|---|---|
| server | Supermicro, board H12DST-B, BIOS 3.7 |
| CPU | 2x AMD EPYC 7402 (Zen 2): 24 cores, 48 threads each; 96 logical CPUs |
| clock | boost off: at most the 2.8 GHz base; governor `performance` |
| caches | per core 32 KB L1d, 32 KB L1i, 512 KB L2; L3 16 MB per CCX of 3 cores (128 MB a socket) |
| SIMD | AVX2, BMI2, no AVX-512: signpost's segments and FB+-tree run their AVX2 paths |
| PEXT | microcoded on Zen 2 (slow): HOT's partial keys use it, so HOT is slowed on this CPU |
| memory | 256 GB: 8 x 32 GB DDR4-3200 RDIMM, 4 of the 8 channels of each socket filled |
| NUMA | 2 nodes, one per socket; distance 10 local, 32 remote |
| OS | Ubuntu 26.04.1 LTS, kernel 7.0.0-44; transparent huge pages `madvise`; GCC 15.2.0, jemalloc 5.3.0 |

How the runs used it: memory interleaved over both sockets (`numactl --interleave=all`), 1, 24 and 48
threads (one thread per core). Each table ran twice, the second round in the opposite order of indexes;
the two agree within 1-2% on most columns. YCSB is the 100M-key workload with records; SOSD 100M keys
with 16M operations each; the strings are 10M keys sampled from each file (docs/keys.md, "Data sets").
`update-lock/`: the two builds interleaved, three rounds on YCSB, two on the URLs, and one run on one
socket with its own memory (`numactl --cpunodebind=0 --membind=0`, 24 threads: `local.tsv`).

Against the desktop of the other results (Ryzen 7 9800X3D, Zen 5, up to 5.2 GHz, 96 MB of L3 on one
die, one NUMA node), one thread here runs at about half the speed, and half of its memory accesses go to
the other socket: single-thread numbers are not comparable across the two.
