# Model checking

`make model-check` checks the tree's lock-free protocols with [GenMC](https://github.com/MPI-SWS/genmc), a stateless model checker for C. GenMC runs a small concurrent program over **every** execution a memory model allows: every interleaving, and every reordering the model permits. It reports any failed assertion, read of uninitialized memory, or access to freed memory.

This covers what testing on x86 cannot. An x86 machine keeps loads in order and stores in order. So a missing acquire or release changes no result there, and the linearizability suite ([../linearizability/mutations.md](../linearizability/mutations.md)) cannot see it. Neither can ThreadSanitizer for the version lock's fences: its build drops them (`src/base/lock.h`).

The models compile the real headers and sources of `src/`. Only what a model cannot take is stood in for, and each file says what.

| model | checks | code under test |
|---|---|---|
| `version_lock.c` | a reader whose `vl_valid` succeeds saw no write half done; two writers and a quiet update race it | `src/base/lock.h` |
| `key_publication.c` | a key copy published into a node: a reader that compares the bytes behind a new separator pointer, with no validation in between (as `node_route_tie_` may), sees them written | `src/base/key.h` (`sp_key_wr`, `sp_key_rd`), `src/tree/keys.h` (`key_own`) |
| `record_publication.c` | a value whose record its reader dereferences: after an insert, and after a quiet update that gives the version back unchanged | `src/node/settle.h` (`node_leaf_append`), `src/base/lock.h`; put.c's quiet update mirrored |
| `epoch_reclamation.c` | nothing is freed while an operation that may read it runs: a reader inside `ebr_enter` / `ebr_exit`, a writer that retires and then reclaims | `src/mem/ebr.c` (compiled in), `src/mem/mem.h` (`ebr_enter`) |

## Memory models

Every model runs under three memory models:

| memory model | stands for | role |
|---|---|---|
| RC11 | the C11 memory model: what the language promises | verdict |
| IMM | a model of weakly ordered hardware (ARM, POWER), compilation included | verdict |
| TSO | x86 | for reference: what x86 alone would show |

GenMC's TSO keeps atomic accesses in program order, but not plain ones, which the compiler may move. So it is no verdict on code that publishes plain data, such as a record's contents.

## Weakenings

A model that passes on broken code checks nothing. So `check.py` also runs each model once per **weakening**: one fence or one acquire / release dropped from the real source, in a scratch copy. Each weakening must be caught under RC11 or IMM. A weakening named `harmless-` must instead pass, because the code does not need what it removes.

| weakening | TSO | RC11 | IMM |
|---|---|---|---|
| `valid-no-fence`: `vl_valid` without its acquire fence | passes | caught | caught |
| `upgrade-no-fence`: `vl_upgrade` without its release fence | passes | caught | caught |
| `unlock-relaxed`: `vl_unlock`'s store relaxed | passes | caught | caught |
| `key-load-relaxed`: `sp_key_rd`'s pointer word relaxed | caught | caught | caught |
| `key-store-relaxed`: `sp_key_wr`'s pointer word relaxed | caught | caught | caught |
| `ebr-enter-unfenced`: `ebr_enter`'s seq_cst store and load as release and acquire | caught | caught | caught |
| `free-an-epoch-early`: reclaim after one epoch, not two (a logic error) | caught | caught | caught |
| `harmless-insert-value-relaxed`: `node_leaf_append` stores the value relaxed | passes | passes | passes |
| `harmless-quiet-update-relaxed`: a quiet update stores the value relaxed | caught | passes | passes |

What this shows:

- **The version lock's three fences are each needed, and x86 hides all three.** They pass under TSO and fail under RC11 and IMM. The seqlock argument in `src/base/lock.h` holds, and now it is checked.
- **`ebr_enter` needs its seq_cst, on x86 too.**
  - The slot's store and the epoch's re-read are a store followed by a load. That is the one reordering x86 makes.
  - Without the store's place in a single order with the reclaimer's loads, the reclaimer can miss a reader that has just entered and free what that reader then reads.
  - The linearizability suite never hit this window. GenMC finds it in under a second, under every model.
- **A key copy needs the pointer word's release and acquire.** This is the race ThreadSanitizer found and 37db9ee fixed. Even under TSO it fails, because the bytes are plain stores that the compiler may move past a relaxed one.
- **A value's release is not needed under C11, on either path.**
  - A reader dereferences a record only after `vl_valid` succeeds.
  - **After an insert**, a successful validation means the reader read a version from after the insert's unlock (release), so it sees the record.
  - **After a quiet update**, the version comes back unchanged. But a reader that read the new value synchronizes with `vl_upgrade`'s release fence through `vl_valid`'s acquire fence, so it sees the record written before the lock.
  - The release on the value stays anyway. It is free on x86, and it is what ThreadSanitizer, which drops the lock's fences, sees. `src/node/mutate.h` says so.

## Running it

```bash
docker pull genmc/genmc
make model-check
```

`make model-check` takes about a minute. It needs Docker and GenMC's image (GenMC v0.19, LLVM 19, at the time of writing). `python3 test/model-checking/check.py version_lock.c` runs one model. To run one model by hand:

```bash
docker run --rm -v $PWD:/w -w /w genmc/genmc genmc --imm -- -Isrc -Iinclude test/model-checking/version_lock.c
```

## Limits

- **A model checks the code it runs, on the executions of its few threads.** These are two to four threads doing one or two operations each. They cover the protocols, not the tree: no model runs a split or a descent. Those run in the linearizability suite, whose coverage of everything but memory order is measured there.
- **`epoch_reclamation.c` is bounded** (`--unroll=6`). The epoch's slot-count update is a weak CAS loop, and one execution in which every CAS fails spuriously is cut at the bound. Every other execution, 7314 of them, runs to its end.
- **Stand-ins:**
  - GenMC's C library has no `calloc`, and it takes no `memcpy` or `memcmp` of a length unknown at compile time, so byte loops stand in.
  - It has no thread-local structs, so `mem.c`'s per-thread state is reached through a thread-local pointer.
  - Its static and stack addresses do not fit a key's 55-bit pointer, so key bytes live on the heap, as the tree's own copies always do.
  - put.c's quiet update is static in `leaf_put`, so its two lines are mirrored.
