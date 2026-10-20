# Linearizability

`make linearizability` checks that concurrent `sp_get`, `sp_put` and `sp_del` are linearizable. In a linearizable index, every operation appears to take effect at one moment between its call and its return, so every result is one a single-threaded index could have given in some order of those moments. The other tests check invariants and values that only one thread writes. This one lets every thread read, overwrite and delete the same keys while leaves split, shift and are unlinked under them.

It has two parts:

| part | language | does |
|---|---|---|
| `history_recorder.c` | C, links `libsignpost.a` | runs the threads and writes down every operation on the watched keys: client, operation, key, input, result, output, call time, return time |
| `checker/` | Go, [Porcupine](https://github.com/anishathalye/porcupine) | reads the history and decides, key by key, whether it is linearizable |

Porcupine is a linearizability checker made for this: given operations with call and return times and a sequential model, it searches for a valid order of the moments (Wing & Gong, with Lowe's cache). Linearizability is a local property: a history is linearizable if the history of each key is. So the checker splits the history by key and checks every key on its own against a one-key model (absent, or present with a value), in parallel.

## What a run does

1. **Background.** Before any recorded operation, it fills 64 regions of 2048 keys each, so that the tree has thousands of leaves and zloc builds its tables. Churn threads (`--churn-threads`) then insert and delete whole windows of 96 of these keys. Half of the windows sit right around a watched key, so the leaves under the recorded operations keep splitting, shifting and being unlinked. The churn runs alone for a moment before recording starts, so that the recorded operations meet a tree that is already being reshaped. These operations are not recorded: keys are independent, so they cannot change whether a watched key's history is linearizable. They only make the tree move under it.
2. **Recorded operations.** Recording threads (`--threads`) run random gets (40%), puts (35%) and deletes (25%) on the watched keys (`--watched-keys` per round), each between two `CLOCK_MONOTONIC` readings.
3. **Rounds.** Each round uses new watched keys, in the same gaps between background keys and so in the same leaves, one offset further on. A thread moves to the next round on its own, after its share of operations. This keeps every key's history short; see Limits.
4. **The end.** The main thread reads every watched key once more (recorded) and runs `sp_check`.

Every put of a watched key writes a value no other put writes, so a value read back names its put. In `--mode string` the value is a record that holds its key (`key_of`). A watched key's record is never freed while the tree is alive: the free function given to `sp_retire` overwrites the record's key bytes instead. That keeps the values unique, and a tree that still read a retired record would compare against a wrong key and give a wrong answer, which the checker would see. Background records are freed for real, so `MODE=asan` and `MODE=tsan` builds see reads of freed records.

`make linearizability` runs each configuration in `LINEARIZABILITY_RUNS` once per seed in `LINEARIZABILITY_SEEDS`, each on a new tree. The configurations are `mode:recording threads:watched keys per round`:

| run | what it stresses |
|---|---|
| `u64:8:256`, `string:8:256` | many keys, a few writers each, all over the tree |
| `u64:16:8`, `string:16:8` | a few keys every thread fights over |

`MODE=tsan make linearizability` does the same under ThreadSanitizer.

## Output and failures

A passing history is deleted, since they are 50 to 100 MB each. A failing one stays in `build/linearizability/`, and the checker writes an HTML timeline of each failing key (at most 3) to `build/linearizability/failures/`. Open one in a browser: it shows the key's operations as bars per client, and the longest prefix of them that could be put in order, step by step, with the state after each step. The first operation that no order explains is where to look.

The checker exits with 0 when every key is linearizable, 1 when some key is not, 2 for bad input, and 3 when the search timed out on some key without a verdict.

To run the two parts by hand:

    make build/release/history_recorder build/linearizability-checker
    build/release/history_recorder --mode string --threads 16 --watched-keys 8 --out /tmp/history.tsv
    build/linearizability-checker -visualize-dir /tmp/failures /tmp/history.tsv

`checker/main_test.go` (run by the build of the checker) feeds the model hand-written histories, three linearizable and four not, so that a pass means the checker can fail.

## Limits

- **Scans are not checked.** `sp_scan` is not linearizable by its contract (`include/signpost.h`): each leaf is read as a snapshot, but the scan as a whole is not. Its weaker guarantees need a checker of their own.
- **History length per key.** For every state it reaches, Porcupine's search keeps the set of operations it has already placed in order. That costs about n² / 8 bytes for n operations on one key, so 200,000 operations on one key need about 5 GB, and the checker runs one key per CPU at a time. The rounds keep each key at about 200 to 3,500 operations. The checker refuses a key with more than `-max-operations-per-key` (default 40,000) rather than run out of memory.
- **Timestamps** are taken outside the call, so each recorded interval contains the real one, and the check stays sound. Wide intervals only make it more lenient.
- **Coverage is random.** A pass means no violation in these interleavings, on this machine. More seeds, `MODE=tsan` (different timing) and other node sizes (`EXTRA=-DSP_NODE_SIZE=256`) widen it.
