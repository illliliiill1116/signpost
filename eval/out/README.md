# Results

Two machines. **`epyc-7402/`** is a two-socket server, 2x AMD EPYC 7402 (Zen 2, 48 cores, no AVX-512;
[its README](epyc-7402/README.md)), bare metal, the code of 2026-12-16: two rounds that mostly agree within
1-2%. Read it first. Every other file is from the desktop below.

| file | what |
|---|---|
| `epyc-7402/ycsb-100M.tsv` | YCSB 100M with records: load, C, A, E at 1, 24 and 48 threads; ART-OLC, FB+-tree, HOT, `nop+key`, `zloc+key` |
| `epyc-7402/sosd-100M.tsv` | SOSD books and osm_cellids, 100M keys, the same operations (16M each) |
| `epyc-7402/str-real.tsv` | Common Crawl URLs and Wikipedia titles, 10M keys sampled; with `nop` and `zloc` |
| `epyc-7402/str-load.tsv` | the same strings loaded on 48 threads |
| `epyc-7402/update-lock/` | the update lock (docs/leaf.md) against the version lock it replaced; one socket against two |

These runs predate the update lock: their A columns at 24 and 48 threads are the version lock's, which
`update-lock/` shows 1.5 and 2.4 times lower. On this CPU HOT is slowed by PEXT (microcoded on Zen 2), and
one thread runs at about half the desktop's speed (boost off, and half the memory on the other socket).

The desktop: AMD Ryzen 7 9800X3D (8 cores, 16 threads), WSL2, 2026-10 to 2026-12. Throughput
is in millions of operations per second (Mops), memory in MB of resident set. Runs on this machine vary by
5-30% from one boot to the next (HOT itself moved by up to 30%): compare rows of one file, which were run
together, not numbers across files.

Every index pays for records the same way: a value is a handle to a record that holds the key, and an
index compares keys there when it must. `zloc+key` is signpost with the zloc model reading keys
from records (`sp_new` with `key_of`). A tree of 8-byte keys held in its leaves (the `zloc` rows of
`tails-20M.tsv`) is a different contract and is compared only with itself.

The files named `-2029b95` are of the current code, with leaf tails and the update lock. Every other
file is older. Leaf tails ([docs/leaf.md](../../docs/leaf.md)) raised signpost's load by 35-50% and left
gets and updates flat, and `tails-20M.tsv` has the before and after side by side.

| file | what | when |
|---|---|---|
| `str-real-2029b95.tsv` | real strings (URLs, titles), 10M keys, at 2029b95: ART-OLC, FB+-tree, HOT, `nop`, `zloc` | 2026-12-16 |
| `sosd-100M-2029b95.tsv` | SOSD books, osm_cellids and fb, 100M keys, at 2029b95, with the learned index ALEX+ | 2026-12-16 |
| `sosd-sorted-100M-2029b95.tsv` | the same keys inserted in ascending order (ALEX+: the upper half after a bulk load of the lower) | 2026-12-16 |
| `lat-2029b95.tsv` | operation times (p50 to p99.99, max) of `zloc+key` and `nop+key` on YCSB 100M, books and fb, and in round 5 of ART-OLC, FB+-tree and HOT beside `zloc+key` | 2026-12-16 |
| `ycsb-100M-2029b95.tsv` | the same at 2029b95 (leaf tails, the update lock), with `nop+key`; every index on the same boot | 2026-12-16 |
| `ycsb-100M-key.tsv` | YCSB load, C (reads), A (50% updates), E (scans) at 1 and 16 threads, 100M keys: ART-OLC, FB+-tree, HOT, `zloc+key` | 2026-10-17 / 19 |
| `ycsb-100M-uniform.tsv` | the same keys, uniform and zipfian reads at 1, 8 and 16 threads | 2026-10-19 |
| `sosd-100M.tsv` | SOSD books and osm_cellids, 100M keys, the YCSB operations | 2026-10-18 / 19 |
| `learned-100M.tsv` | the learned indexes ALEX+ and LIPP+ (GRE's concurrent versions) against `zloc+key` | 2026-10-18 |
| `str.tsv` | synthetic string keys (random, shared prefix, mixed; 32, 64, 128 bytes), 10M keys: ART, FB+-tree, HOT, `nop`, `zloc` | 2026-10-18 |
| `str-load-threads.tsv` | real strings (Common Crawl URLs, Wikipedia titles) and synthetic ones, the load on 1, 8 and 16 threads | 2026-10-19 |
| `tails-20M.tsv` | leaf tails against the tree before them, YCSB 20M and real strings, with ART and HOT | 2026-11-10 |
| `ablation.tsv` | what each of zloc's mechanisms earns in `make eval` ([docs/zloc.md](../../docs/zloc.md) §9) | 2026-10-17 |
| `nop.tsv`, `zloc.tsv` (and `.txt`) | `make eval` output: landing quality per scenario | 2026-10-20 |

How each was produced: [eval/README.md](../README.md) and the comment lines at the top of each file.
The design notes in `docs/` quote measurements of earlier versions whose result files were not kept.

## In short

On the server (the update lock's numbers from `update-lock/`):

- **Reads** lead on every data set at every thread count: YCSB 100M C48 105 against ART's 80 (one thread:
  level with ART on both sockets, 9% ahead on one socket with its own memory), SOSD one thread 22-54% ahead,
  URLs and titles 25% ahead. `nop+key` reads at half of `zloc+key`'s: the lead is the model's.
- **Updates under skew** (YCSB A): with the update lock 36 at 48 threads, level with FB+-tree (37), ART 15,
  HOT 6.
- **Scans**: YCSB E48 52 against FB+-tree's 29; on strings level with FB+-tree.
- **Load**: behind ART on 8-byte keys (1.8 against 2.1) and behind FB+-tree on strings (URLs 0.49 against
  0.67). Memory as before: about 25% over ART and HOT on YCSB, level with them on strings.

On the desktop, the files before 2029b95 (the README's Benchmarks has the current code):

- **8-byte keys and YCSB** (100M, records for everyone): `zloc+key` has the fastest reads, updates and
  scans of the four at 1 and 16 threads (C1 7.2-7.6 against HOT 5.8 and ART 5.7; E16 29 against FB+-tree
  24). ART loads faster (4.2 against 2.9-3.0 before leaf tails); signpost takes 25% more memory than ART
  and HOT (3197 MB against about 2550).
- **SOSD** (books, osm): the same picture, reads and scans ahead, more memory than HOT.
- **Learned indexes**: ALEX+ is clearly faster than `zloc+key` on YCSB keys (C1 11.9 against 7.1) and loads
  faster, but its scans livelock once keys were inserted after a bulk load; LIPP+ needs more than 11 GB at
  100M keys.
- **Strings**: gets ahead of ART, FB+-tree and HOT on URLs, titles and random strings since segments, but
  5-13% behind HOT on synthetic keys with a long shared prefix; scans ahead everywhere. The load on URLs
  is below FB+-tree's (0.9 against 1.7 at one thread before leaf tails, about 1.15 after).
