# signpost

[![check](https://github.com/illliliiill1116/signpost/actions/workflows/check.yml/badge.svg)](https://github.com/illliliiill1116/signpost/actions/workflows/check.yml)

A concurrent B+-tree that guesses where a key is, then checks.

A hint model guesses the leaf each operation starts from, not the key's place in it. A leaf finds a key
among its up to 152 in one step, so the guess needs no finer precision than that. The tree checks the
guess, so a wrong guess costs a few extra steps, never a wrong result. Keys are byte strings of 1 to 255
bytes, or 8-byte integers.

The default model is zloc, for **z**oom with **loc**al maintenance: tables that map a key's leading
bytes to its leaf, repaired where they go stale. The others are `nop` (no model, the baseline) and
`chaos` (wrong on purpose, for tests). The model and a few parameters are chosen at compile time in
[src/base/config.h](src/base/config.h).

The model and the tree are fully decoupled, and the tree is heavily optimized on its own. Its tuning
was judged with zloc on, though, so it may lean toward zloc a little. The benchmarks below show the
tree both with the model and without it (`nop`).

To use it, start with [docs/usage.md](docs/usage.md): how to build, a first program, the rules a program
must follow, and what signpost is for.

## Benchmarks

Millions of operations per second. Load is inserting every key into an empty index on one thread. C is
reads (zipfian), A is half updates and E is short scans with 5% inserts, and the number after the letter
is the thread count. YCSB's keys are the integers 1 to 100M in random order
([how they are made](eval/README.md#8-byte-keys-make-bench-ext-make-bench-ycsb)). signpost keeps its keys
in the user's records, so to be fair every index stores records: a value is a handle to a record that
holds the key. `nop` is the same tree without a model, so the gap to zloc is what the model adds.

![YCSB on both machines: signpost leads reads, scans and, on the desktop, updates](docs/img/ycsb.svg)

![Real strings on both machines: signpost leads reads on URLs and titles](docs/img/strings.svg)

**Two-socket server**: 2x AMD EPYC 7402 (Zen 2, 48 cores), the mean of two rounds
([details](eval/out/epyc-7402/README.md)). HOT is left out because it relies on PEXT, which Zen 2 runs
slowly in microcode.

**Desktop**: AMD Ryzen 7 9800X3D (8 cores, 16 threads) under WSL2, every index on the same boot
([YCSB](eval/out/ycsb-100M-2029b95.tsv), [strings](eval/out/str-real-2029b95.tsv)).

<details><summary>The numbers, with memory</summary>

Two-socket server:

| YCSB, 100M keys | load | C1 | C48 | A48 | E48 | memory |
|---|---|---|---|---|---|---|
| **signpost, zloc** | 1.77 | 2.28 | **104.9** | 36.4 | **52.4** | 3197 MB |
| signpost, `nop` | 1.08 | 1.18 | 56.3 | **38.3** | 38.5 | 3167 MB |
| ART-OLC | **2.06** | **2.33** | 76.5 | 14.8 | 13.3 | **2544 MB** |
| FB+-tree | 1.04 | 1.39 | 62.4 | 37.0 | 28.8 | 3025 MB |

| strings, 10M keys | URLs C1 | URLs C48 | titles C1 | titles C48 | URLs load |
|---|---|---|---|---|---|
| **signpost, zloc** | **1.15** | **51.3** | **1.44** | **60.1** | 0.49 |
| signpost, `nop` | 0.82 | 39.1 | 1.22 | 56.6 | 0.51 |
| FB+-tree | 0.90 | 34.8 | 1.14 | 45.7 | **0.67** |
| ART-OLC | 0.50 | 21.3 | 0.73 | 30.0 | 0.44 |

Desktop:

| YCSB, 100M keys | load | C1 | C16 | A16 | E16 | memory |
|---|---|---|---|---|---|---|
| **signpost, zloc** | **4.38** | **7.58** | **74.9** | **67.4** | **38.8** | 3197 MB |
| signpost, `nop` | 2.62 | 3.13 | 37.8 | 34.3 | 26.9 | 3167 MB |
| ART-OLC | 3.62 | 5.68 | 68.2 | 54.6 | 10.7 | **2544 MB** |
| HOT | 1.76 | 5.96 | 57.2 | 45.4 | 14.3 | 2575 MB |
| FB+-tree | 2.54 | 4.28 | 51.7 | 44.6 | 24.4 | 3025 MB |

| strings, 10M keys | URLs C1 | URLs C16 | titles C1 | titles C16 | URLs load |
|---|---|---|---|---|---|
| **signpost, zloc** | **3.09** | **33.4** | **3.84** | **47.6** | 1.30 |
| signpost, `nop` | 2.40 | 27.0 | 3.09 | 34.3 | 1.27 |
| HOT | 2.81 | 32.0 | 3.37 | 34.7 | 1.20 |
| FB+-tree | 2.40 | 28.7 | 3.01 | 34.8 | **1.63** |
| ART-OLC | 1.33 | 15.0 | 1.81 | 21.5 | 0.94 |

</details>

- **Reads** are the fastest on YCSB and strings on both machines, 4-48% ahead of the next index. The one
  exception is YCSB on one server thread, where ART is level. Without the model, reads drop to about half.
- **Scans** lead on YCSB at 1.6-1.8 times FB+-tree's. On strings they trail FB+-tree by 7-9% on URLs and
  lead it by 14-30% on titles.
- **Updates** under skew lead on the desktop and are level with FB+-tree on the server.
- **Weaker**: loads are behind ART on the server's YCSB and behind FB+-tree on strings, and memory is
  about a quarter above ART and HOT on YCSB.

**Against a learned index** (desktop, SOSD, 100M keys, [random order](eval/out/sosd-100M-2029b95.tsv),
[in order](eval/out/sosd-sorted-100M-2029b95.tsv)). zloc is close to a learned index, but it predicts
only a key's leaf, not its position. So it is fair to ask how the two compare. ALEX+ is tested where
learned indexes are strong (books, Amazon book sales ranks, a smooth key distribution) and where they are
weak: osm and fb (OpenStreetMap cell ids and Facebook user ids), whose keys a model fits badly, and keys
that arrive in order. It is bulk-loaded with all the keys, or with half and then given the rest one by
one.

![SOSD reads: ALEX+ leads on books, signpost on osm and fb](docs/img/learned.svg)

![Inserts of keys in ascending order: signpost and FB+-tree far ahead of ALEX+, HOT and ART-OLC](docs/img/inorder.svg)

<details><summary>The numbers</summary>

| keys in random order | books C1 | books C16 | osm C1 | osm C16 | fb C1 | fb C16 |
|---|---|---|---|---|---|---|
| **signpost, zloc** | 6.15 | 60.8 | **5.50** | **60.9** | **6.22** | **64.9** |
| signpost, `nop` | 2.95 | 38.0 | 3.03 | 40.1 | 3.10 | 39.5 |
| ALEX+, all bulk-loaded | 9.12 | **85.8** | 5.08 | 53.6 | 4.02 | 45.3 |
| ALEX+, half bulk-loaded | **9.40** | 84.2 | 4.79 | 47.5 | 3.85 | 43.4 |
| HOT | 5.38 | 49.2 | 5.09 | 40.1 | 5.31 | 48.1 |
| FB+-tree | 3.95 | 47.2 | 3.67 | 41.8 | 3.96 | 47.0 |
| ART-OLC | 3.34 | 44.8 | 3.47 | 45.4 | 3.37 | 44.5 |

| keys in ascending order | books load | osm load | fb load | books C16 | osm C16 | fb C16 |
|---|---|---|---|---|---|---|
| **signpost, zloc** | 19.3 | 15.8 | 16.0 | 75.2 | **62.4** | 57.3 |
| ALEX+, lower half bulk-loaded | 5.6\* | 7.0\* | 7.1\* | **88.5**\* | 49.2\* | 40.8\* |
| FB+-tree | **21.2** | **20.8** | **20.5** | 49.4 | 52.9 | **58.4** |
| HOT | 7.9 | 7.6 | 8.0 | 55.6 | 52.4 | 51.7 |
| ART-OLC | 8.7 | 7.6 | 7.6 | 52.4 | 51.5 | 48.1 |

</details>

\* ALEX+ loses keys here. It accepts every insert, but afterwards 1.9% of books' keys are not found
(2077 of osm's, 420 of fb's). [eval/ext/alex_lost.cpp](eval/ext/alex_lost.cpp) reproduces this outside
the benchmark.

- **Where a model fits** (books), ALEX+ reads 1.4-1.5 times as fast as zloc. **Where it does not** (osm,
  fb), zloc leads ALEX+ by 8-55% at one thread and 14-43% at 16, and ALEX+ falls behind HOT on fb. zloc
  repairs its tables where the data is irregular.
- **In-order inserts**: zloc takes them at 2.3-3.4 times ALEX+'s rate. ALEX+ also uses 17-32% more
  memory, its scans livelock after inserts (so there is no E column), and it takes only 8-byte keys.
  signpost needs no bulk load and takes byte strings.

**Operation times** (desktop, YCSB 100M, [data and method](eval/out/lat-2029b95.tsv)). Every operation is
timed. Records are made before the load, so their page faults are not counted. Percentiles past p99.9
are left out because under WSL2 they measure interrupts.

![Operation times from p50 to p99.9: signpost fastest at the median everywhere, shortest scan tail, longest insert p99](docs/img/latency.svg)

<details><summary>signpost with and without the model, ns, several rounds</summary>

A range is the lowest and highest of the rounds.

| operation | threads | zloc p50 | zloc p99 | zloc p99.9 | `nop` p50 | `nop` p99 | `nop` p99.9 |
|---|---|---|---|---|---|---|---|
| insert (load) | 1 | 144 | 2816 | 4096-4352 | 288 | 2688 | 4864 |
| read (C) | 16 | 128-136 | 544 | 640 | 336 | 736-768 | 896-1024 |
| update (A) | 16 | 168-176 | 496-512 | 640-30720 | 368 | 736 | 32768 |
| scan of 1..100 (E) | 16 | 352-368 | 960-992 | 1152-1216 | 512 | 1152 | 1408 |
| insert (E) | 16 | 68 | 2816-3200 | 6144-30720 | 128 | 3712 | 32768 |

</details>

- The model halves the median and shortens every tail.
- Updates at 16 threads have the same tail in all four indexes, p99.9 4.6-5.6 us with zloc the shortest.
  It comes from hot keys under zipf and from the machine, and from run to run it reaches about 30 us.
- One tail is signpost's own: 1% of inserts take 2.7 us or more (ART-OLC 0.4, HOT 1.2, FB+-tree 1.9), with
  `nop` too. An insert appends its key to the leaf unsorted
  ([leaf tails](docs/leaf.md#leaf-tails-inserts-that-do-not-look-for-their-place)), so most likely these
  are the inserts that find a leaf full and must sort it or split it.

The other indexes: ART-OLC, HOT and FB+-tree are built from
[IndexResearch](https://github.com/Spear-Neil/IndexResearch) (commit 6b88c1d, with
[eval/ext/indexresearch.patch](eval/ext/indexresearch.patch) so that it compiles with GCC 15).

- **ART-OLC**: the adaptive radix tree (V. Leis, A. Kemper, T. Neumann, *The Adaptive Radix Tree: ARTful
  Indexing for Main-Memory Databases*, ICDE 2013) with optimistic lock coupling (V. Leis, F. Scheibner,
  A. Kemper, T. Neumann, *The ART of Practical Synchronization*, DaMoN 2016). The code is from
  [index-microbench](https://github.com/wangziqi2016/index-microbench).
- **HOT**: R. Binna, E. Zangerle, M. Pichl, G. Specht, V. Leis, *HOT: A Height Optimized Trie Index for
  Main-Memory Database Systems*, SIGMOD 2018. The ROWEX version is from
  [speedskater/hot](https://github.com/speedskater/hot).
- **FB+-tree**: Y. Chen, A. Li, W. Li, L. Deng, *FB+-tree: A Memory-Optimized B+-tree with Latch-Free
  Update*, PVLDB 18(6), 2025 ([paper](https://www.vldb.org/pvldb/vol18/p1579-li.pdf)). IndexResearch is
  its authors' repository.
- **ALEX+**: ALEX (J. Ding et al., *ALEX: An Updatable Adaptive Learned Index*, SIGMOD 2020) made
  concurrent by C. Wongkham, B. Lu, C. Liu, Z. Zhong, E. Lo, T. Wang, *Are Updatable Learned Indexes
  Ready?*, PVLDB 15(11), 2022. The code and its settings are from their benchmark,
  [GRE](https://github.com/gre4index/GRE).

## Correctness

- **Unit tests** (`test/t_*.c`): one program per layer, from the version lock up to the tree, each
  checked against a plain sorted array where there is one. `sp_check` (`src/tree/check.c`) verifies the
  tree's invariants: fences, key order, prefixes and separators. Every test also runs under
  AddressSanitizer and ThreadSanitizer.
- **Any hint is safe**: the whole suite also runs with `chaos`, a model that proposes wrong leaves on
  purpose. The results must not change.
- **Linearizability** ([test/linearizability/](test/linearizability/README.md)): many threads get, put,
  delete and scan the same keys while leaves split, pass keys to a neighbour and are unlinked under them.
  Every operation is recorded with its call and return time, and
  [Porcupine](https://github.com/anishathalye/porcupine) checks that each key's history is linearizable.
  Scans are checked against their own, weaker contract.
- **Mutation testing** ([mutations.md](test/linearizability/mutations.md)): a pass only means something
  if the suite fails on a broken tree. So typical concurrency bugs were planted in the code one at a
  time (a missing validation, a version not bumped, keys compared wrongly, memory freed too early), and
  the suite run on each. Of 33 such bugs it caught 29. GenMC catches two of the other four, one is
  harmless under C11, and one is a use-after-free window too narrow for AddressSanitizer. Five harmless
  changes, planted as controls, all passed, so the suite gives no false alarms.
- **Model checking** ([test/model-checking/](test/model-checking/README.md)): GenMC runs the lock-free
  protocols (the version lock, key and record publication, the per-leaf lock that updates take, epoch
  reclamation) over every execution that the C11 memory model and a model of weakly ordered hardware
  (ARM, POWER) allow. This finds bugs that x86 hides. Each model is also run with one fence or one
  acquire / release removed from the real source, and must catch it.

## Reading order

1. [src/hint/hint.h](src/hint/hint.h): the valid-start lemma, the one idea the design rests on. A model only
   proposes where an operation starts and the tree checks it, so results never depend on the model.
2. [src/tree/walk.h](src/tree/walk.h) and [src/tree/get.c](src/tree/get.c): the descent, the landing on a
   proposed node, and a lookup.
3. [docs/zloc.md](docs/zloc.md): the default model, with a small tree worked through by hand, what each of
   its mechanisms earns, and what was tried and dropped.
4. The design notes: [docs/keys.md](docs/keys.md) (byte-string keys held in records),
   [docs/leaf.md](docs/leaf.md) (leaf layout, prefix truncation, leaf tails, deletes),
   [docs/segments.md](docs/segments.md) (zloc on keys that share long prefixes, like URLs). Each gives
   the design, why it is so, what each piece earned and what was tried instead.
5. [eval/README.md](eval/README.md) and [eval/out/README.md](eval/out/README.md): how the model is judged,
   and the results.

## Layout

Each directory depends only on the ones above it in this list.

| dir | what | depends on |
|---|---|---|
| `src/base/` | configuration, key type, version lock, atomics helpers | nothing |
| `src/node/` | node layout and in-node operations (search, insert, shift, split) | base |
| `src/mem/` | type-stable node arena and epoch-based reclamation | base, node |
| `src/hint/` | hint interface (`hint.h`) and the models behind it (`models/`), [how to add one](src/hint/README.md) | base, node, mem |
| `src/tree/` | the index itself: `tree.c` create/destroy, `walk.h` descent and hint landing, `get.c` `put.c` `del.c` `scan.c`, `smo.h` `split.c` `shift.c` structure changes, `check.c` invariant checker | all of the above |
| `include/` | the public API, `signpost.h` | |
| `eval/` | hint evaluation: scenarios, scoring standard, regression baseline (`make eval`) | all of the above |
| `test/` | one program per layer (`t_*.c`), auto-discovered | |
| `test/model-checking/` | the lock-free protocols under GenMC: every execution the C11 and weak hardware models allow (`make model-check`, needs Docker) | lock.h, key.h, settle.h, ebr.c |
| `test/linearizability/` | concurrent histories checked for linearizability with Porcupine (`make linearizability`, needs Go) | the public API |

## Build and test

    make test            # build and run every test in MODE (release|debug|asan|tsan)
    make quick           # the everyday check: debug + tsan, default features (zloc hint) and every other hint model
    make matrix          # every mode and feature set, slow, for releases
    make linearizability # concurrent get/put/delete/scan histories checked with Porcupine (needs Go, see test/linearizability/README.md)
    make model-check     # the lock-free protocols under GenMC, weak memory models included (needs Docker, see test/model-checking/README.md)
    make eval            # how good is each hint model? see eval/README.md (about 10 s per model)
    make eval-check      # fail if the model under development regressed against eval/baseline/
    make bench-perf      # real throughput and hardware counters per hint model (eval/README.md)
    make bench-stress    # threads, latency of single operations, growth and hard keys (eval/README.md)

## Related work

[LearnedStore](https://github.com/shubhajeet/learnedStore) (HDIS 2023) also predicts the leaf rather than
the key's position, on LeanStore: a spline over the leaves' largest keys, retrained in background threads
once its guesses go wrong, for 8-byte keys. zloc instead repairs its tables where a guess went wrong, on
the threads that made it, and handles byte strings.
[HydraList](https://www.vldb.org/pvldb/vol13/p1332-mathew.pdf) (VLDB 2020) also lets the layer above the
leaves fall behind, but that layer indexes every leaf and must be brought up to date. In signpost the tree
keeps its inner levels, so the model never has to be right or complete.

## License

Apache-2.0, see [LICENSE](LICENSE).
