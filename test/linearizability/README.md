# Linearizability

`make linearizability` checks that concurrent `sp_get`, `sp_put` and `sp_del` are linearizable, and that concurrent `sp_scan` keeps its weaker contract. In a linearizable index, every operation appears to take effect at one moment between its call and its return, so every result is one a single-threaded index could have given in some order of those moments. The other tests check invariants and values that only one thread writes. This one lets every thread read, overwrite, delete and scan the same keys while leaves split, shift, merge and are unlinked under them, along with the nodes above them.

It has two parts:

| part | language | does |
|---|---|---|
| `history_recorder.c` | C, links `libsignpost-internal.a` (it calls `sp_check`) | runs the threads and writes down every operation on the watched keys: client, operation, key (an id; each key's bytes are listed once at the top), input, result, output, call time, return time |
| `checker/` | Go, [Porcupine](https://github.com/anishathalye/porcupine) | reads the history and decides, key by key, whether it is linearizable |

Porcupine is a linearizability checker made for this: given operations with call and return times and a sequential model, it searches for a valid order of the moments (Wing & Gong, with Lowe's cache). Linearizability is a local property: a history is linearizable if the history of each key is. So the checker splits the history by key and checks every key on its own against a one-key model (absent, or present with a value), in parallel.

## What a run does

1. **Background.** Before any recorded operation, it fills 64 regions of 2048 keys each, so that the tree has thousands of leaves and zloc builds its tables. Churn threads (`--churn-threads`) then insert and delete whole windows of 96 of these keys. Half of the windows sit right around a watched key, so the leaves under the recorded operations keep splitting, shifting, merging and being unlinked. One churn round in 64 is a sweep instead: every background key of three neighbouring regions is deleted in ascending order and then put back. Leaves then empty as first children of their parents, the boundaries above them move, and internal nodes whose leaves all go (where no watched key is present) are unlinked as well. The churn runs alone for a moment before recording starts, so that the recorded operations meet a tree that is already being reshaped. These operations are not recorded: keys are independent, so they cannot change whether a watched key's history is linearizable. They only make the tree move under it.
2. **Recorded operations.** Recording threads (`--threads`) run random gets (35%), puts (35%), deletes (25%) and scans (5%) on the watched keys (`--watched-keys` per round), each between two `CLOCK_MONOTONIC` readings.
3. **Rounds.** Each round uses new watched keys, in the same gaps between background keys and so in the same leaves, one offset further on. A thread moves to the next round on its own, after its share of operations. This keeps every key's history short; see Limits.
4. **The end.** The main thread reads every watched key once more (recorded) and runs `sp_check`.

With `--start empty` there is no filling and no warm-up. The tree grows from one leaf while the recorded operations run, so its root splits under them, and zloc builds its first tables meanwhile. A run that has not finished after `--time-limit-s` (default 120) fails as a hang.

Every put of a watched key writes a value no other put writes, so a value read back names its put. In `--mode string` and `--mode hard` the value is a record that holds its key (`key_of`). A watched key's value is its record's address with the low bit set (`key_of` clears it), so a scan's values tell watched records from background ones without reading either. A watched key's record is never freed while the tree is alive: the free function given to `sp_retire` overwrites the record's key bytes instead. That keeps the values unique, and a tree that still read a retired record would compare against a wrong key and give a wrong answer, which the checker would see. Background records are freed for real, so `MODE=asan` and `MODE=tsan` builds see reads of freed records.

## Scans

`sp_scan` is not linearizable as a whole. Its contract (`include/signpost.h`) promises three things:

1. the keys come back strictly ascending;
2. every returned value was in the index under its key at some moment during the call;
3. a key present for the whole call and inside the range the scan covered is returned.

The covered range is `[from, last key returned]`, or `[from, end]` when the scan returned fewer values than it asked for.

The second and third promises come apart into one observation per key, each at its own moment:

- **A watched key the scan returned with value v:** v was that key's value at some moment of the call. That is exactly a get that found v, over the scan's interval.
- **A watched key inside the covered range that the scan did not return:** the key was not present for the whole call, so it was absent at some moment. That is a get that found nothing. This covers the watched keys of every round, not only the current one. The keys of earlier rounds matter most here: they mostly sit still, present or absent, so a scan that skips a present one stands out.

The recorder writes both as `scan` lines in that key's history, and the model treats them as gets. The checker then has to find one order that explains them together with every get, put and delete on the key. This is sound because the real execution satisfies all of them at once. The first promise is checked in the recorder: on all keys in u64 mode, where `sp_scan_u64` returns them, and on the watched keys in string mode.

In string mode a background record may already be freed when the scan returns, so its key cannot be read. The covered range then ends at the last watched key returned. That range is smaller, so there are fewer observations, but none of them is wrong.

Not checked: that each leaf is read as one snapshot. The recorder does not know where the leaves end.

## Runs

`make linearizability` runs each configuration in `LINEARIZABILITY_RUNS` once per seed in `LINEARIZABILITY_SEEDS`, each on a new tree. The configurations are `mode:recording threads:watched keys per round:start`:

| run | what it stresses |
|---|---|
| `*:8:256:full` | many keys, a few writers each, all over the tree |
| `*:16:8:full` | a few keys every thread fights over |
| `*:8:256:empty` | a tree that grows from empty: root splits, the model's first tables |

Each runs with three kinds of key:

- **`u64`:** 8-byte keys.
- **`string`:** URL-like keys of one shape, `https://example.com/tenant/NN/item/NNNNNN`. They share a long prefix, which the leaves' prefixes absorb.
- **`hard`:** strings made to tie, the cases of `docs/keys.md` that the leaves and zloc's segments handle out of the common path:
  - 60 equal bytes, so heads tie past any prefix;
  - runs of zero bytes;
  - a region whose keys start with 8 bytes of 0xFF, so their heads look like +infinity's;
  - background keys that are prefixes of the watched keys after them (`"..j"` < `"..j\0"` < `"..j\0..."`);
  - tails of zero, 0xFF and letter bytes, up to the 255-byte limit.

  Ties make a search compare whole keys, a leaf's range move its prefix (heads widened or taken again), and zloc fall back to its byte-compared segments.

Every run happens twice: once on the normal build, and once on a build with schedule noise (`SP_FEAT_NOISE`, `src/base/config.h`). In the noise build, one version-lock step in 8 pauses for a random length, now and then for microseconds. These pauses fall between a reader's loads and its validation, and inside every writer's critical section. A race needs two threads within the same few nanoseconds; the pauses stretch those windows, so random scheduling hits them far more often. [mutations.md](mutations.md) shows what the noise buys.

`MODE=tsan make linearizability` does the same under ThreadSanitizer, and `MODE=asan` under AddressSanitizer.

## Output and failures

A passing history is deleted, since they are 50 to 100 MB each. A failing one stays in `build/linearizability/`, and the checker writes an HTML timeline of each failing key (at most 3) to `build/linearizability/failures/`. Open one in a browser: it shows the key's operations as bars per client, and the longest prefix of them that could be put in order, step by step, with the state after each step. The first operation that no order explains is where to look.

The checker exits with 0 when every key is linearizable, 1 when some key is not, 2 for bad input, and 3 when the search timed out on some key without a verdict.

To run the two parts by hand:

    make build/release/history_recorder build/linearizability-checker
    build/release/history_recorder --mode string --threads 16 --watched-keys 8 --out /tmp/history.tsv
    build/linearizability-checker -visualize-dir /tmp/failures /tmp/history.tsv

`checker/main_test.go` (run by the build of the checker) feeds the model hand-written histories, five linearizable and six not, so that a pass means the checker can fail.

## Limits

- **History length per key.** For every state it reaches, Porcupine's search keeps the set of operations it has already placed in order. That costs about n² / 8 bytes for n operations on one key, so 200,000 operations on one key need about 5 GB, and the checker runs one key per CPU at a time. The rounds keep each key at a few hundred to about ten thousand operations, scan observations included. The checker refuses a key with more than `-max-operations-per-key` (default 40,000) rather than run out of memory.
- **Timestamps** are taken outside the call, with fences between the clock and the call (`call_time`, `return_time`). Without them the CPU may read the clock before the call's last store is visible, and a correct history fails by a few nanoseconds. With them each recorded interval contains the real one, and the check stays sound. Wide intervals only make it more lenient.
- **Coverage is random.** A pass means no violation in these interleavings, on this machine. More seeds, `MODE=tsan` (different timing) and other node sizes (`EXTRA=-DSP_NODE_SIZE=512`, the smallest that builds) widen it. [mutations.md](mutations.md) measures what the suite catches: 29 of 33 planted concurrency bugs.
- **Memory order.** x86 keeps loads in order and stores in order, so a missing acquire or release changes no result there. Only ThreadSanitizer sees such a bug on x86, and only sometimes. A weakly ordered machine (ARM) or a model checker is needed. The same holds for the one reordering x86 does make, a store followed by a load, inside a window too narrow to hit.
