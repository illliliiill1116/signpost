# Evaluation

How fast is signpost, and how much of that is the hint model? Three kinds of measurement answer it, from
the most exact to the most real:

| tool | answers | how | time |
|---|---|---|---|
| `make eval` | how well does each hint model guess? | deterministic scenarios, one thread, counts node visits | about 13 s |
| `make bench-perf`, `make bench-stress` | how fast is signpost on real hardware? | 20M keys, wall clock and hardware counters | 20-40 min, about 1 h |
| `make bench-ext`, `bench-ycsb`, `bench-str` | how does it compare with other indexes? | the same workload files on every index | an hour or more each |

The tests (`make test`, `make quick`) decide correctness. Nothing here does.

## 1. Landing quality: `make eval`

    make eval                          # every model in EVAL_MODELS (Makefile), side by side
    make eval EVAL_ARGS=--quick        # 50k keys instead of 400k (mostly "no table": tables start at 1024 leaves)
    make eval EVAL_ARGS="--only churn" # only scenarios whose name contains "churn"
    make eval-check [EVAL_MODEL=zloc]  # fail if the model regressed against eval/baseline/<model>.tsv
    make eval-baseline                 # accept the current numbers as the new baseline (on purpose, on its own)

Output goes to `eval/out/<model>.{tsv,txt}`. Each run is single-threaded and seeded, so every column but
`mops` is the same bit for bit from run to run.

### What is measured

Every `get`, `put` and `del` asks the model for a candidate leaf (`hint_land`), and the tree records how
that **landing** turned out (`SP_FEAT_METER`, compiled in by `make eval`). Each outcome is charged a cost
in node visits:

| outcome | meaning | cost |
|---|---|---|
| HIT | the candidate covered the key | 1 |
| WALKED | covered after `k` steps right (`k <= SP_HINT_MAX_HOPS`) | `1 + k` |
| NONE | the model proposed nothing (no table, or the key is outside it) | `H`, a descent from the root |
| REJECTED | the candidate was locked, not a leaf of this tree, above the key, or changed | `1 + H` |
| FALLBACK | still not there after `SP_HINT_MAX_HOPS` steps | `MAX_HOPS + 1 + H` |
| (any of these, from level `L`) | a candidate above the leaves also goes `L` steps down | `+ L` |

`H` is the tree's height at the end of the phase. With no hint every operation costs `H`.

**The model's own lookups are charged too.** Each dependent load a model makes inside `hint_land` (a
table header, an entry, each sub-table level, counted with `HINT_COUNT_LOAD()`) adds `LOAD_WEIGHT` =
0.25 node visits. The tables are small and stay cached and tree nodes do not, so a load is cheaper than
a visit, but not free. A model with two more loads per lookup therefore pays half a visit. 0.25 is a
judgement, not a measurement. The wall-clock benchmarks check whether the proxy is right.

The columns, per scenario phase (`get` is reads, `wr` is puts and deletes):

| column | meaning |
|---|---|
| `hit` | exact hits, in percent of that operation type |
| `near` | hits plus landings that walked one step |
| `miss` | NONE, REJECTED and FALLBACK |
| `up` | landings that started above the leaves and still arrived (counted here, not in `hit` and `near`, or a model that always proposed the root would be 100% "near") |
| `hops` | average steps right, over the landings that arrived |
| `loads` | average model loads per operation |
| `visits` | average node visits per operation, all types, model loads included |
| `gain` | `H / visits`: **how many times fewer nodes an operation touches than with no hint** (`nop` is 1.000) |
| `B/leaf` | bytes of model tables per leaf |
| `rb`, `rp` | rebuilds and repairs during the phase |
| `mops` | throughput, noisy, for sanity only |

### The scenarios

Each scenario (`eval.c`) combines a key distribution, an update pattern and a query mix.

| distributions (`workload.h`) | |
|---|---|
| `uniform`, `stride` | |
| `dense` | 1, 2, 3, ... |
| `cluster` | 64 zipf-weighted clusters with log-uniform widths |
| `loguni` | as many keys in every power of two |
| `pareto` | dense runs separated by huge voids |
| `fractal` | Cantor dust |
| `twoblock` | two dense blocks half the key space apart |
| `timestamp` | ascending, small random gaps |

Patterns:

- a static load, then reads
- append: ascending inserts, reads biased to the latest keys
- grow while reading, and shrink to 50%, 10% and 1%
- delete a contiguous 40% and refill it
- steady churn: delete one live key, insert one dead one
- a sliding window, as a queue does
- a hot window of 2% that moves across the key space, with local deletes and re-inserts
- a distribution shift: uniform keys, then a clustered block far above them

Queries: uniform over the live keys, zipf (a fixed popular subset), the latest keys, or a mix of zipf,
uniform and 10% absent keys.

### The standard

A model is judged on three things, in this order. The scorecard under the table prints all three.

1. **Safe**: no harmful phase. A phase is harmful when `gain < 0.98`, that is, when the hint makes
   operations touch more nodes than no hint would. A model that can be slower than `nop` on some workload
   is not acceptable as a default, however well it does elsewhere.
2. **Accurate**: every phase with at least 2000 reads must land within one step on `get` at least this
   often:
   - **easy** scenarios (`uniform`, `dense`, `stride`, `timestamp`): **95%**
   - **medium** (`cluster`, `pareto`, `fractal`): **85%**
   - **hard** (`loguni`, `twoblock`, the distribution shift): **70%**

   Phases that miss are marked `!`, and "below target" counts them.
3. **Cheap**: table bytes per leaf and maintenance (rebuilds, repairs) are reported, and `eval-check`
   lets neither grow by more than 10% without a deliberate baseline update.

The headline number is `gain(geomean)`, over all phases and per class. Bigger is better, and `nop` is
1.000.

### Regression gate

`eval/baseline/<model>.tsv` is the accepted result of the model under development. `make eval-check`
fails if any phase gets worse than it by more than 1 point of `get_near`, 3% of `visits` or 10% of
`B/leaf`, or if a phase disappears. After a real improvement, run `make eval-baseline` and review the
diff. Tuning a parameter, changing a model, or changing the tree in a way that moves leaves around should
all be judged by this, not by one scenario.

### Adding a scenario

Write a `run_<kind>` function in `eval.c`, with each measured phase between `ph_begin` and `ph_end`, and
add a row to `SCENARIOS` with its distribution, query mix and class. A new distribution goes in
`workload.h` (`dist_t`, `draw` or `pool_make`). Then run `make eval-baseline`: the gate compares by
scenario and phase name, so new rows are simply added.

### Limits

- Single-threaded on purpose, so that hit rates are deterministic and compare exactly. How models behave
  under concurrency is tested by the test suite (`make quick`), not here.
- `visits` is a proxy. It counts node visits, not cache misses, and it prices a landing and a descent
  step the same. The wall-clock benchmarks (`make bench`, `make bench-perf`) are the check against real
  hardware.

## 2. Real hardware

### `make bench-perf`

The final word on speed. `eval/bench.c --scenario` builds a big tree (`PERF_N` keys, default 20M, not
timed), then times one single-threaded phase of `PERF_OPS` operations. `eval/perf.py` also counts that
phase with hardware counters (`perf stat --control` runs them for that phase only). The suite:

| scenario | keys | the measured phase |
|---|---|---|
| `read` | uniform (uniform and zipf queries), cluster, loguni | gets of live keys |
| `append` | timestamp, pareto | the upper half of the keys inserted in ascending order on top of the lower half, each insert followed by a get of a recent key |
| `churn` | uniform, cluster | delete a live key, insert a dead one, two gets |
| `window` | cluster | a 2% hot window drifting over the keys: 80% gets, 20% deletes and re-inserts inside it |

For each scenario and model it reports the throughput (`Mops`, and `x nop`), the model's table bytes
per leaf, its rebuilds and repairs during the phase, and per operation:

| column | event (AMD Zen) | meaning |
|---|---|---|
| `cycles`, `instr` | `cycles`, `instructions` | core cycles and instructions |
| `fill_l2` / `fill_l3` / `fill_dram` | `ls_dmnd_fills_from_sys.{local_l2,local_ccx,dram_io_all}` | demand loads that missed L1, by where they were served from |
| `dtlb`, `walk` | `ls_l1_d_tlb_miss.{all,all_l2_miss}` | L1 data-TLB misses, and of those the page walks |

- `PERF_REPEAT=3` runs everything three times and reports medians, and the spread of the throughput.
- `PERF_ONLY=append` narrows the suite to the named scenarios.
- A run longer than `--timeout` (600 s) is reported as timed out, which is itself the result.
- Output: the table, and `eval/out/perf.tsv`.

It needs `perf` with access to the PMU (this works under WSL2). On other CPUs, change the event names in
`eval/perf.py`. The whole suite takes 20-40 minutes at 20M keys with three models. Run nothing else
meanwhile: it shares the caches and the memory bandwidth.

`make bench` is a quicker check: load, gets and a 90/10 get-update mix per distribution and model.

### `make bench-stress`

What the suite above leaves out (`STRESS` in `eval/perf.py`, models `STRESS_MODELS`, default `nop zloc`):

- **many threads**: `--threads T` replays the phase from T threads, in blocks of 256 operations dealt
  round robin.
- **the latency of single operations**: `--lat` times every operation with the TSC into a log-linear
  histogram, and reports p50, p99, p99.9 and p99.99 in ns and the slowest one in µs.
- **scenarios built to be hard**:

| scenario | the measured phase |
|---|---|
| `grow` (uniform, cluster, loguni; 1 and 8 threads) | the tree grows 4x by random inserts, each followed by a get: the model's rebuilds or relays happen here |
| `append` pareto, timestamp (4 threads) | as above, with keys that leap over voids and appenders that meet at the end |
| `shift` cluster | N uniform keys in the lowest quarter deleted while N keys of the distribution arrive in the upper half |
| `read` outlier, fractal, twoblock | key sets hard for tables: a range 2^20 times wider than the bulk, a Cantor dust, two far blocks |
| `churn` outlier; `read` uniform at 8 and 16 threads; `churn` uniform, `grow` uniform, `window` cluster at 8 | |

The slowest operation is the column to watch. A model that does anything in one go (a rebuild) shows it
there and nowhere else, since p99.99 and throughput hide it. Compare it with `nop`'s, which comes from
page faults and the scheduler (at 16 threads on 16 logical CPUs, milliseconds). About an hour at 20M
keys with three models.

## 3. Against other indexes

### The indexes

ART-OLC, FB+-tree, HOT and BTreeOLC come from [IndexResearch](https://github.com/Spear-Neil/IndexResearch)
(`IDX`, default `~/index_research/IndexResearch`), commit 6b88c1d with `eval/ext/indexresearch.patch`
applied (two fixes so that it compiles with GCC 15), built with its own CMake. `EXT_IDX` picks them, and
masstree and stx also work. The learned indexes ALEX+ and LIPP+ come from
[GRE](https://github.com/gre4index/GRE) (`GRE`, commit e807edc, `make build/ext/xbench-alex`). `EXT_SP` names the signpost builds by hint model (`nop`, `zloc`).

**Records, the same for everyone.** Every index stores a pointer to a 16-byte key-value record, allocated
per insert and per update, read by every lookup, and counted in its MB column. signpost does the same:
`xbench --index NAME+key` builds it with records (`key_of`, the record holding its key big-endian), so
every row is like for like. Scans read no records on either side. Every binary links jemalloc.

What the others keep per key (from their sources):

- ART-OLC and HOT keep only a 63-bit tuple id in the leaf, and load the key from the record to confirm a
  match.
- FB+-tree keeps a 1-byte fingerprint and a record pointer per slot, and confirms on the record.
- BTreeOLC keeps the full key and a payload (the harness passes the record pointer as payload).

### 8-byte keys: `make bench-ext`, `make bench-ycsb`

**The YCSB files.** `eval/ext/ycsb_gen.c` writes them: the keys 1..N in random order, and C, A and E with
YCSB's zipfian skew (0.99), the popular keys spread over the key space. The README's numbers use

    make build/ext/ycsb_gen
    mkdir -p ~/index_research/workloads100m
    build/ext/ycsb_gen ~/index_research/workloads100m 100000000 32000000

The 20M files that `make bench-ext` picks up (`YCSB_DIR`) are the same files cut down: the operations on
keys up to 20M, and one in five of E's inserts. From a directory that holds `100m/` and an empty `20m/`:

    for f in load run_a run_c; do awk '$2 <= 20000000' 100m/$f.dat > 20m/$f.dat; done
    awk '($1 == "INSERT" && $2 % 5 == 0) || ($1 != "INSERT" && $2 <= 20000000)' 100m/run_e.dat > 20m/run_e.dat

`eval/ext/keys.c` writes a workload as files, and `eval/ext/xbench.cpp` runs it on each index alike.

- **`make bench-ext`**: 20M keys of a distribution in random insertion order, then 20M uniform and 20M
  zipf lookups of loaded keys. Each index loads on one thread, then looks up on 1 thread (uniform, zipf)
  and on 8 and 16 threads after a warm-up, then runs YCSB workload A (half reads, half updates of zipf
  keys) on 1, 8 and 16 threads. About an hour for four workloads.
- **`make bench-ycsb`**: YCSB's workloads at 100M keys (`YCSB_BIG`, default
  `~/index_research/workloads100m`, indexes `YCSB_IDX`, default `art fb hot`, and `EXT_SP`). The load,
  then C (reads), A (half updates) and E (scans of 1..100 keys with 5% inserts), each on 1, 8 and 16
  threads. E's operations are cut into three parts, one per run, so that every insert is of a new key.
  One index is in memory at a time. Results in `eval/out/ycsb.tsv`.
- **SOSD's integer sets** (books, osm_cellids, fb): `keys --sosd FILE --n N --q R` writes the same files,
  `N` keys sampled evenly, then YCSB's C, A and E. `--sorted` writes the load in ascending order, as
  timestamps arrive. `XB_BULK` sets the share of keys a learned index bulk-loads (xbench.cpp).
  `eval/ext/alex_lost.cpp` checks ALEX+ alone on keys inserted in order, where it loses some.
- **Operation times**: `xbench --ycsb --lat` times every operation instead of the throughput, with
  percentiles per phase and kind, and an empty timed operation as the floor. `XB_POOL=n` makes the
  records before the load, so that the first touch of their pages is not timed. Results:
  `eval/out/lat-2029b95.tsv`.

### Byte strings: `make bench-str`

The same on byte-string keys (`eval/ext/sbench.cpp`, [docs/keys.md](../docs/keys.md) "Data sets"):
`STR_DISTS` (`rand prefix mixed`) by `STR_LENS` (`32 64 128`) at `STR_N` (10M) keys, on `STR_IDX`
(`art fb hot`) and signpost.

- The keys and operations are generated in each process from a fixed seed. 95% of the keys are loaded,
  and the rest are E's inserts.
- C is scrambled-zipf gets (plus one uniform run on 1 thread), A is half updates, and E is scans of
  1..100 keys with 5% inserts.
- Records are IndexResearch's `KVPair<String, uint64_t>` on every side.
- ART-OLC can livelock in E (scans with concurrent inserts, as its wrapper says). So each run has a
  timeout (`STR_TMO`), and keeps the columns it finished, marked `hung`.
- Results in `eval/out/str.tsv`.
