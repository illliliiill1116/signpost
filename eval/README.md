# Hint evaluation

How good is a hint model? `make eval` answers with numbers, on strict, deterministic
scenarios, for every model in `EVAL_MODELS` (Makefile), side by side. Nothing here
affects correctness (the tests do that); this measures speed-relevant behaviour.

    make eval                          # run every model in EVAL_MODELS, print the comparison
    make eval EVAL_ARGS=--quick        # 50k keys instead of 400k (tables below 1024 leaves do not exist, so quick mostly shows "no table")
    make eval EVAL_ARGS="--only churn" # scenarios whose name contains "churn"
    make eval-check [EVAL_MODEL=zoom]  # fail if the model (default zloc) regressed against eval/baseline/<model>.tsv
    make eval-baseline                 # accept the current numbers as the new baseline (deliberately, on its own)

Output lands in `eval/out/<model>.{tsv,txt}`. The models run side by side, about 13 seconds in all
(each run is single-threaded and seeded, so everything but the `mops` column is reproducible bit for bit).

## What is measured

How the hint **landings** turned out, counted in node visits (below): that is what the standard judges.
Next to it, for reference, what the whole operation cost in **cache misses** on a simulated machine (the
section after). The final word on speed is real hardware (`make bench-perf`, the last section).

Every `get`, `put` and `del` asks the hint model for a candidate leaf (`hint_land`) and the
tree records how that **landing** turned out (`SP_FEAT_METER`, compiled in by `make eval`):

| outcome | meaning | cost it is charged |
|---|---|---|
| HIT | the candidate covered the key | 1 node visit |
| WALKED | covered after `k` steps right (`k <= SP_HINT_MAX_HOPS`) | `1 + k` |
| NONE | the model proposed nothing (no table, key outside it) | `H` (descend from the root) |
| REJECTED | candidate was locked / not a leaf of this tree / above the key / changed | `1 + H` |
| FALLBACK | still not there after `SP_HINT_MAX_HOPS` steps | `MAX_HOPS + 1 + H` |
| (either, from level `L`) | a candidate above the leaves also goes `L` steps down | `+ L` |

`H` is the tree height at the end of the phase. With no hint every operation costs `H`.

**The model's own lookups are charged too.** Each dependent load a model makes inside `hint_land` (table header +
entry, each sub-table level ...; counted with `HINT_COUNT_LOAD()`) adds `LOAD_WEIGHT` = 0.25 node visits: the
tables are small and stay cached, tree nodes do not, so a load is cheaper than a visit but not free. A
model with two more loads per lookup therefore pays half a visit. 0.25 is a judgement, not a measurement: the
large-tree wall-clock benchmark (`make bench`) is what checks whether the proxy is right.

Columns (per scenario phase; `get` = reads, `wr` = `put`+`del`):

- `hit` exact hits, `near` = hit + walked by one step, `miss` = NONE + REJECTED + FALLBACK, all in percent of that operation type.
  `hit` and `near` are about the leaf the model named: a landing that started above the leaves is in `up` instead
  (otherwise a model that always proposes the root would be 100% "near");
- `up` percent of operations whose landing started above the leaves (and still arrived);
- `hops` average steps right over landed operations; `loads` average model loads per operation;
- `visits` average node visits per operation (all types, including the charged model loads), `gain = H / visits`: **how many times fewer nodes the operation touches than with no hint**. `nop` is 1.000 by definition;
- `B/leaf` bytes of model tables per leaf; `rb`, `rp` rebuilds and repairs during the phase; `mops` throughput (noisy, for sanity only).

### Cache misses

What a hint saves is cache misses, and what it costs is cache misses too: its own tables, and the room
they take from the tree. The upper levels of the tree are small and usually cached, so a descent mostly
misses on the lowest levels and in the leaf, which no hint avoids; a table that does not stay cached can
easily cost more than it saves. Bytes per leaf do not say which: it depends on how big the cache is
compared with the index. So the evaluation simulates the cache.

- **The trace.** The tree reports every node header, every key a binary search probes, every slot it
  reads and every range an insert, delete or split moves; the model reports every table word its landing
  reads (`HINT_TOUCH`), the entries it rewrites, and a whole new table when it builds one
  (`HINT_TOUCH_RANGE`). Maintenance runs inside operations, so a rebuild's walk over the leaf chain is
  charged to the operation that did it. All of it is `src/base/touch.h`, compiled in only by `make eval`.
- **The machine.** Fully associative LRU caches of 64-byte lines (`eval/cache.h`; one recency list serves
  every size, by LRU's inclusion property). The sizes are **0.2%, 1% and 4% of the full index** of the
  scenario (its key count in nodes `FILL` = 69% full, plus the levels above), fixed for the scenario and the
  same for every model; model tables are not part of the estimate, so they compete for the cache like
  everything else. A ratio, not a size, because that is what carries over between machines: a 96 MB L3 over a
  20 GB index is 0.5%, a 32 MB one over 2 GB is 1.6%. The caches warm through every phase; only the operations
  inside a measured phase are counted.
- **Columns.** `miss_<size>` cache misses per operation; `step_<size>` dependent miss steps per operation:
  a dependent access (`SP_TOUCH`, `HINT_TOUCH`) together with the accesses issued alongside it
  (`SP_TOUCH_PAR`, `HINT_TOUCH_PAR`), counted when at least one of them missed, i.e. the misses the operation
  waited for one after another. Two independent probes whose misses overlap are one step. The scorecard
  divides `nop`'s misses by the model's at the same size: **cache gain**, 1.000 = no better than no hint.

The scenarios (`eval.c`) combine a **key distribution**, an **update pattern** and a **query mix**:

- *distributions* (`workload.h`): `uniform`, `dense` (1,2,3..), `stride`, `cluster` (64 zipf-weighted clusters, log-uniform widths), `loguni` (equally many keys per binade), `pareto` (dense runs separated by huge voids), `fractal` (Cantor dust), `twoblock` (two dense blocks half the key space apart), `timestamp` (ascending, small random gaps);
- *patterns*: static load then read; append (ascending inserts, latest-biased reads); grow while reading; shrink to 50/10/1%; delete a contiguous 40% and refill; steady churn (delete one live key, insert one dead one); sliding window (a queue); a hot window of 2% that moves across the key space with localized delete/re-insert; a distribution shift (uniform keys, then a clustered block far above them);
- *queries*: uniform over live keys, zipf (a fixed popular subset), latest, mixed (zipf + uniform + 10% absent keys).

## The standard

A model is judged on three things, in this order. All are printed by the scorecard under the table.

1. **Safe**: *harmful phases = 0* on the visits line: a phase is harmful when `gain < 0.98`, the hint
   makes operations touch more nodes than no hint. A model that can be slower than `nop` on some
   workload is not acceptable as a default, however well it does elsewhere.

   The cache line of the scorecard (cache gains, and phases with more misses than `nop`) is a reference,
   not part of the standard. On real hardware it misjudged: at 20M-100M keys `zoom` reads 2.1-2.3x faster
   than `nop` (`make bench-perf`), where the cache model called them even at 4%. It counts misses of one
   cache level and takes every hit as free, while most of the time of a descent goes to dependent L2/L3
   hits, branch misses and instructions of the inner-node searches. It is still right about the misses
   that reach DRAM (mostly the leaf search, which no hint avoids) and about maintenance traffic.
2. **Accurate**: every phase with at least 2000 reads must reach, on `get`, a within-one-hop rate of
   - **easy** scenarios (`uniform`, `dense`, `stride`, `timestamp`): **95%**
   - **medium** (`cluster`, `pareto`, `fractal`): **85%**
   - **hard** (`loguni`, `twoblock`, the distribution shift): **70%**

   Phases that miss are marked `!`. "Below target" counts them.
3. **Cheap**: table bytes per leaf and maintenance (rebuilds, repairs) are reported; `eval-check`
   lets neither grow by more than 10% without a deliberate baseline update.

The headline number is `gain(geomean)` over node visits, overall and per class; the cache gains follow
as a reference. Bigger is better; `nop` is 1.000.

### Regression gate

`eval/baseline/<model>.tsv` is the accepted result of the model under development.
`make eval-check` fails if any phase gets worse than it by more than 1 point of `get_near`, 3% of
`visits`, or 10% of `B/leaf`, or disappears. Cache misses are reported, not gated. After a real improvement, `make eval-baseline` and review
the diff. Tuning a parameter, changing a model, or changing the tree in a way that moves leaves around
should all be judged by this, not by one scenario.

### Adding a scenario

Write a `run_<kind>` function in `eval.c` (bracket each measured phase with `ph_begin` / `ph_end`)
and add a row to `SCENARIOS` with its distribution, query mix and class. A new distribution goes in
`workload.h` (`dist_t`, `draw` or `pool_make`). Rerun `make eval-baseline`: the gate compares by
(scenario, phase) names, so new rows are simply added.

### Limits

Single-threaded on purpose: hit rates are deterministic, so they can be compared exactly. The
concurrent behaviour of models is tested by the test suite (`make quick`), not here. `visits` is a
proxy: it counts node visits, not cache misses, and it prices a landing and a descent step equally.

The cache model is a model: one level, LRU, no hardware prefetch (a sequential range counts every line),
no other cores sharing the cache, no application data competing for it, and it charges a write like a
read. The wall-clock benchmark (`make bench`) remains the check against real hardware.

## Real hardware: `make bench-perf`

The final word on speed. `eval/bench.c --scenario` builds a big tree (`PERF_N` keys, default 20M; not
timed), then times one single-threaded phase of `PERF_OPS` operations, which `eval/perf.py` also counts
with hardware counters (`perf stat --control`: the counters run for that phase only). The suite:

| scenario | keys | the measured phase |
|---|---|---|
| `read` | uniform (uniform / zipf queries), cluster, loguni | gets of live keys |
| `append` | timestamp, pareto | the upper half of the keys inserted in ascending order on top of the lower half, each insert followed by a get of a recent key |
| `churn` | uniform, cluster | delete a live key, insert a dead one, two gets |
| `window` | cluster | a 2% hot window drifting over the keys: 80% gets, 20% delete / re-insert inside it |

Per scenario and model: throughput (`Mops`, and `x nop`), and per operation:

| column | event (AMD Zen) | meaning |
|---|---|---|
| `cycles`, `instr` | `cycles`, `instructions` | core cycles and instructions |
| `fill_l2` / `fill_l3` / `fill_dram` | `ls_dmnd_fills_from_sys.{local_l2,local_ccx,dram_io_all}` | demand loads that missed L1, by where they were served from |
| `dtlb`, `walk` | `ls_l1_d_tlb_miss.{all,all_l2_miss}` | L1 data-TLB misses, and of those the page walks |

plus the model's table bytes per leaf and its rebuilds / repairs during the phase. `PERF_REPEAT=3` runs
everything three times and reports medians (and the spread of the throughput); `PERF_ONLY=append`
narrows the suite. A run that takes longer than `--timeout` (600 s) is reported as timed out, which is
itself the result. Output: the table, and `eval/out/perf.tsv`.

Needs `perf` with access to the PMU (it works under WSL2); on other CPUs, change the event names in
`eval/perf.py`. The whole suite takes 20-40 minutes at 20M keys with three models; do not run anything
else meanwhile, it shares the caches and the memory bandwidth.

## Stress: `make bench-stress`

What the suite above leaves out (`STRESS` in `eval/perf.py`, models `STRESS_MODELS`, default nop zoom
zloc): many threads (`--threads T` replays the phase from T threads, blocks of 256 operations dealt round
robin), the latency of single operations (`--lat`: every operation timed with the TSC into a log-linear
histogram; p50 / p99 / p99.9 / p99.99 in ns and the slowest one in us), and scenarios built to be hard:

| scenario | the measured phase |
|---|---|
| `grow` (uniform, cluster, loguni; 1 and 8 threads) | the tree grows 4x by random inserts, each followed by a get: the model's rebuilds or relays happen here |
| `append` pareto, timestamp (4 threads) | as above; keys that leap over voids, and appenders that meet at the end |
| `shift` cluster | N uniform keys in the lowest quarter deleted while N keys of the distribution arrive in the upper half |
| `read` outlier, fractal, twoblock | key sets hard for tables: a 2^20 times wider range than the bulk, a Cantor dust, two far blocks |
| `churn` outlier; `read` uniform at 8 and 16 threads; `churn` uniform, `grow` uniform, `window` cluster at 8 | |

The slowest operation is the column to watch: a model that does anything in one go (a rebuild) shows it
there and nowhere else (p99.99 and throughput hide it). Compare with nop's, which is page faults and the
scheduler (at 16 threads on 16 logical CPUs, milliseconds). About an hour at 20M keys with three models.

## Against other indexes: `make bench-ext`

`eval/ext/keys.c` writes one workload as files (20M keys of a distribution in random insertion order,
20M uniform and 20M zipf lookups of loaded keys; or a YCSB load / run-C pair), and `eval/ext/xbench.cpp`
runs it on each index alike: single-threaded load, then lookups on 1 thread (uniform, zipf) and on 8 and
16 threads, after a warm-up, then YCSB workload A (half reads, half updates of zipf keys; the YCSB pair
uses its own `run_a.dat`) on 1, 8 and 16 threads. The external indexes come from IndexResearch (`IDX`, default
`~/index_research/IndexResearch`, built with its CMake): ART-OLC, FB+-tree, HOT, BTreeOLC (`EXT_IDX`;
masstree and stx also work). They store a pointer to a 16-byte key-value record (allocated per insert and
per update, read by every lookup, counted in their MB column); signpost does the same (its value is a
pointer to such a record, which a lookup reads), so every row is like for like. Scans read no records on
either side. Every binary links jemalloc. About an hour for four workloads at 20M.

`make bench-ycsb` runs YCSB's own workloads at 100M keys (`YCSB_BIG`, default `~/index_research/workloads100m`;
`YCSB_IDX`, default `art fb hot`, and `EXT_SP`): the load, then C (reads), A (half updates) and E (scans of
1..100 keys, 5% inserts), each on 1, 8 and 16 threads; E's operations are cut in three parts, one per run,
so every insert is of a new key. Results in `eval/out/ycsb.tsv`. One index is in memory at a time.

`make bench-str` does the same on byte-string keys (`eval/ext/sbench.cpp`, docs/keys.md "Benchmarks"):
`STR_DISTS` (`rand prefix mixed`) x `STR_LENS` (`32 64 128`) at `STR_N` (10M) keys, `STR_IDX` (`art fb
hot`) and zloc. The keys and operations are generated in each process from a fixed seed: 95% of the keys
are loaded, the rest are E's inserts; C is scrambled-zipf gets (and one uniform run on 1 thread), A half
updates, E scans of 1..100 keys with 5% inserts. Records are IndexResearch's `KVPair<String, uint64_t>`
on every side. ART-OLC can livelock in E (scans with concurrent inserts, as its wrapper says): each run
has a timeout (`STR_TMO`) and keeps the columns it finished, marked `hung`. Results in `eval/out/str.tsv`.

What the external indexes keep per key (read in their sources): ART-OLC and HOT keep only a 63-bit tuple
id in the leaf and load the key from the record to confirm a match; FB+-tree keeps a 1-byte fingerprint
and a record pointer per slot and confirms on the record; BTreeOLC keeps the full key and a payload (the
harness chooses the record pointer as payload). `EXT_SP` names signpost builds: a hint model (with the
default fingerprints beside the sorted keys, `SP_FEAT_LEAF_TAGS`), optionally suffixed `-notags` (binary
search in the leaf) or `-room` (no fingerprints, but their bytes set aside, so the node capacity matches).
`xbench --index NAME+key` builds signpost as a tree with records instead (`key_of`; the record holds its key
big-endian, still 16 bytes): the leaf layout of byte-string keys, on the same integer workload.
The ablation of the in-leaf search is e.g. `EXT_SP="nop-notags nop zloc-notags zloc-room zloc"`.
