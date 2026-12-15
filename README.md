# signpost

An ordered index (B+tree shape, lock-free readers) built layer by layer. Keys are byte strings of
1..255 bytes (or 8-byte integers); a hint model (default zloc) proposes the leaf an operation starts
from. The hint model and a few parameters are compile-time switches, documented in
[src/base/config.h](src/base/config.h). The hint models are `nop` (none: the baseline), `chaos` (hostile,
for tests) and `zloc`; earlier ones (dmap, zoom, pfx) are in the git history.

## Reading order

1. [src/hint/hint.h](src/hint/hint.h): the valid-start lemma, the one idea the design rests on. A model only
   proposes where an operation starts; the tree checks the proposal, so results never depend on the model.
2. [src/tree/walk.h](src/tree/walk.h) and [src/tree/get.c](src/tree/get.c): the descent, the landing on a
   proposed node, and a lookup.
3. [docs/zloc.md](docs/zloc.md): the default model, with a small tree worked through by hand, what each of
   its mechanisms earns, and what was tried and dropped.
4. The design notes: [docs/keys.md](docs/keys.md) (byte-string keys held in records),
   [docs/leaf.md](docs/leaf.md) (leaf layout, prefix truncation, leaf tails),
   [docs/segments.md](docs/segments.md) (zloc on strings that projections cannot tell apart). They record
   decisions as they were made, with the measurements of the day.
5. [eval/README.md](eval/README.md) and [eval/out/README.md](eval/out/README.md): how the model is judged,
   and the results.

## Layout

Each directory depends only on the ones above it in this list.

| dir | what | depends on |
|---|---|---|
| `src/base/` | configuration, key type, version lock, atomics helpers | nothing |
| `src/node/` | node layout and in-node operations (search, insert, shift, split) | base |
| `src/mem/` | type-stable node arena and epoch-based reclamation | base, node |
| `src/hint/` | hint interface (`hint.h`) and the models behind it (`models/`) | base, node |
| `src/tree/` | the index itself: `tree.c` create/destroy, `walk.h` descent and hint landing, `get.c` `put.c` `del.c` `scan.c`, `smo.h` `split.c` `shift.c` structure changes, `check.c` invariant checker | all of the above |
| `include/` | the public API, `signpost.h` | |
| `eval/` | hint evaluation: scenarios, scoring standard, regression baseline (`make eval`) | all of the above |
| `test/` | one program per layer (`t_*.c`), auto-discovered | |
| `test/model-checking/` | the lock-free protocols under GenMC: every execution the C11 and weak hardware models allow (`make model-check`, needs Docker) | lock.h, key.h, settle.h, ebr.c |
| `test/linearizability/` | concurrent histories checked for linearizability with Porcupine (`make linearizability`, needs Go) | the public API |

## Adding a hint model

1. Write `src/hint/models/<name>.h` providing `hint_<name>_t` and
   `hint_<name>_{init,free,land}`, optionally `_feedback`, `_on_split`, `_on_unlink`
   (contract: [src/hint/hint.h](src/hint/hint.h)). A model that is larger than one
   file gets its own directory, `src/hint/models/<name>/`, with `<name>.h` as the entry.
   A model talks to the tree only through that interface and the services in
   [src/hint/types.h](src/hint/types.h) (`sp_node_read`, `sp_node_ends`, `sp_node_kids`, `sp_node_cover`; events
   carry their fences as values): no tree headers, no `struct sp`, no node fields. If a model needs
   something else from the tree, add a service there. `make lint-hint` (part of `make quick`) checks it.
2. Add `SP_HINT_<NAME>` to [src/base/config.h](src/base/config.h) and one `#elif` to `hint.h`.
3. Add a line to `FEATURE_SETS` in the Makefile. The whole suite then runs against it.

The valid-start lemma (hint.h) means a model can only affect speed, never results. A
candidate may be a node on any level, not only a leaf: the landing walks right and then down.
`SP_HINT_CHAOS` is the hostile reference: a new model must pass everything chaos passes.

## Build and test

    make test            # build and run every test in MODE (release|debug|asan|tsan)
    make quick           # the everyday check: debug + tsan, default features (zloc hint) and every other hint model
    make matrix          # every mode x every feature set; slow, run before a release
    make linearizability # concurrent get/put/delete/scan histories checked with Porcupine (test/linearizability/README.md; needs Go)
    make model-check     # the lock-free protocols under GenMC, weak memory models included (test/model-checking/README.md; needs Docker)
    make eval            # how good is each hint model? see eval/README.md (about 10 s per model)
    make eval-check      # fail if the model under development regressed against eval/baseline/
    make bench-perf      # real throughput and hardware counters per hint model (eval/README.md)
    make bench-stress    # threads, latency of single operations, growth and hard keys (eval/README.md)
