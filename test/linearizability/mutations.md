# Mutation testing

How strong is `make linearizability`? A pass only means something if the suite fails on a broken tree. `mutations.py` plants one known concurrency bug at a time in a copy of the tree (a git worktree of HEAD under `build/`), runs the whole suite on it, and records whether the suite failed. A planted bug that passes has **survived**: the suite would miss a bug like it.

```bash
make linearizability-mutations
```

That runs every mutation on the release build, three seeds each, in about 45 minutes. `python3 test/linearizability/mutations.py --mode tsan --seeds "1 2" NAME ...` runs chosen mutations under a sanitizer.

Every mutation is an exact text replacement in `src/`. If its text is no longer in the source, the tool says so, and the mutation needs updating. The **controls** are changes that are harmless by design. They must survive; a suite that fails one raises false alarms.

## Results (2026-10-20, updated 2026-11-10 for leaf tails; Ryzen 7 9800X3D, WSL2)

"First suite" is the suite as of e9b6478: no schedule noise, every tree filled before recording, scans observing only the current round's keys. "Now" is the suite as it is. Rows marked *(tails)* came with a leaf's tail (src/node/settle.h: inserts appended, leaves settled when their order is needed); they have no first-suite result.

| mutation | the bug | first suite | now | caught by |
|---|---|---|---|---|
| `get-no-validate` | get: the leaf is not validated after the lookup | caught | caught | checker |
| `step-down-one-check` | descent: the parent is validated once, not again after the child's version is read | survived | caught | checker, noise build |
| `step-right-no-check` | step right: the node is not validated after next's version is read | survived | caught | checker, noise build, empty start |
| `descend-no-right-walk` | descent: never steps right past a node's hi | survived | caught | scan order, noise build, empty start |
| `land-no-lo-check` | hint landing: the candidate's lo is not compared with the key (the valid-start lemma) | caught | caught | hang (the tree loops) |
| `fast-path-no-fences` | fast path: the model's leaf is used without checking its fences | caught | caught | hang |
| `dead-not-marked` | unlink: the unlinked leaf is not marked dead | caught | caught | checker |
| `insert-quiet` | insert: the leaf's version is not bumped | caught | caught | scan order |
| `delete-quiet` | delete: the leaf's version is not bumped | caught | caught | crash |
| `shift-neighbour-quiet` | shift: the neighbour's version is not bumped | survived | caught | scan order, or checker on the noise build |
| `split-leaf-quiet` | split: the split leaf's version is not bumped | survived | caught | checker, noise build, empty start |
| `unlink-parent-quiet` | unlink: the parent's version is not bumped | survived | caught | `sp_check` |
| `node-freed-now` | unlink: the dead leaf freed without a grace period | survived | survived | (asan: no) |
| `record-freed-now` | `sp_retire` frees without a grace period | caught | caught | checker (a poisoned record) |
| `ebr-enter-unfenced` | `ebr_enter`: release store and acquire load instead of seq_cst (x86: no `mfence`) | survived | survived | GenMC (test/model-checking) |
| `scan-no-validate` | scan: a leaf's copy used without validating it | caught | caught | scan order |
| `scan-settle-reload` *(tails)* | scan: after settling a leaf, its version is loaded afresh instead of taken from its own unlock | | caught | scan order, noise build, empty start; five seeds (three missed it) |
| `scan-settle-quiet` *(tails)* | scan: settling a leaf does not bump its version | | caught | scan order |
| `append-sorted-always` *(tails)* | append: an entry after the last counts as in order whatever its key | | caught | hang |
| `settle-no-ties` *(tails)* | settle: entries whose heads are equal are not put in order by their records | | caught | hang, string keys |
| `split-no-settle` *(tails)* | split: a leaf splits without settling its tail first | | caught | hang |
| `unlink-no-widen` | unlink: the left leaf's range widens but its heads keep their prefix | caught | caught | hang |
| `shift-no-widen` | shift: the moved heads keep the giving leaf's prefix | caught | caught | hang |
| `fast-get-no-cover` | fast get: a key not found where the heads tie with the fences is taken as absent | caught | caught | checker |
| `leaf-tie-first-only` | leaf search: among entries whose tag and head equal the key's, only the first is compared | caught | caught | checker |
| `short-prefix-equal` | keys: two keys of up to 8 bytes with equal heads compare equal (`"ab"` == `"ab\0"`) | survived | caught | hang, hard keys only |
| `long-prefix-equal` | keys: a key longer than 8 bytes equals the longer keys it is a prefix of | caught | caught | hang |
| `pinf-by-head` | keys: a key whose first 8 bytes are 0xFF is taken for +infinity | caught | caught | hang |
| `heads-retaken-off-by-one` | leaf: heads taken again one byte past the new prefix | caught | caught | crash |
| `key-publish-relaxed` | key fields: the pointer word relaxed (the race fixed in 37db9ee) | survived | survived | GenMC; tsan once in three runs |
| `value-store-relaxed` | insert: the value stored relaxed | survived | survived | harmless under C11 (GenMC); tsan reports it |
| `control-no-on-shift` | CONTROL: the model is not told of a shift left | survived | survived | (must survive) |
| `control-scan-chain-check` | CONTROL: scan does not check that the next leaf starts where the last ended | survived | survived | (must survive) |
| `control-put-full-unvalidated` | CONTROL: a full leaf is reported full without validating (replaces `control-put-revalidate`: put no longer validates before upgrading) | survived | survived | (must survive) |
| `control-settle-one-at-a-time` *(tails)* | CONTROL: every tail is settled an entry at a time, never merged | | survived | (must survive) |
| `control-split-no-heads` | CONTROL: a split does not take new heads at the halves' longer prefixes | survived | survived | (must survive) |

**15 of 26 caught at first, 22 of 26 by 2026-10-20; with leaf tails, 27 of 31 (five new; counting the reruns below); no control failed.**

`step-right-no-check` survived one run of three seeds on the tree with leaf tails, and one of five seeds. Run again with five seeds, it was caught twice in three runs (main: three in three), each time on the noise build only: its window is one of the narrow ones, on either tree.

The eight mutations from `unlink-no-widen` through `heads-retaken-off-by-one` target how keys that tie are handled. In their rows, "first suite" means the suite just before hard keys were added.

Which run catches a mutation varies between runs, because scheduling is random. Some mutations are caught by the plain build in one run and by the noise build in the next. The table gives where they were caught in the latest run.

## What it taught

**Narrow races needed noise.**
- The version bumps of split, shift and unlink, and the second check of each hand-over-hand step, guard windows only a few nanoseconds wide.
- Random scheduling at full speed did not hit them in seconds of recording.
- `SP_FEAT_NOISE` makes one version-lock step in 8 pause for a random length. That stretches those windows, and four of these mutations were caught only after it was added.

**A fixed tree shape hid the right walk.**
- Split, shift and unlink lock the parent along with the nodes they change, so a descent from the root never needs to step right, except when the root itself splits under it.
- A tree filled before recording never grows, so `descend-no-right-walk` survived.
- `--start empty` grows the tree while it is recorded, and that is what catches it.

**Two mutations make the tree loop forever.**
- In `land-no-lo-check` and `fast-path-no-fences`, a landing that does not check the key against a node's fences can walk the wrong way indefinitely.
- The recorder's time limit (`--time-limit-s`) turns this into a failure, instead of a run that never ends.

**A scan that writes needs its own version.**
- A scan settles a leaf whose tail is not in order yet: it locks the leaf with the version it read, sorts, and unlocks.
- The first version then loaded the leaf's version afresh to read on. A writer could take the leaf in between, split it, and leave it no longer covering the scan's key; the fresh version validated, and the scan returned keys below where it started.
- `make linearizability` caught it at the fourth seed of the 16-thread runs. The scan now reads on under the version its own unlock made (`vl_unlocked`), which is still the leaf it reached; `scan-settle-reload` plants the bug back.

**One check is redundant: `control-scan-chain-check`.**
- The scan checks that each next leaf starts where the last one ended. That can never fail.
  - The scan loads next's version before it validates the current leaf, and a leaf's hi equals its next's lo whenever both are unlocked: split, shift and unlink change both fences under both locks.
  - So once the version checks pass, next's lo is the current leaf's hi.
- Removing the check is harmless, so it became a control.

**URL keys already reach most tie paths; hard keys add the short ones.**
- Seven of the eight key-shape mutations were caught before hard keys existed, by the URL-like string keys.
- Three things make even those keys tie:
  - every one of them starts with the same 8 bytes (`https://`), so a fence comparison falls to the tie path on nearly every operation;
  - a leaf of a record tree keeps heads of a few bytes, so heads tie inside a leaf all the time;
  - a split takes the shortest separator (`"apr"`), so prefix relations between a separator and real keys are everywhere.
- Only keys of up to 8 bytes that are prefixes of each other (`short-prefix-equal`) needed the hard keys.
- The hard keys found no bug in the tree itself, on the release build or under ThreadSanitizer.

**What survives, and why.**
- **`node-freed-now`** only breaks memory safety, never a result.
  - Every path to an unlinked leaf is closed: hand-over-hand descents fail their validation, and hint landings reject `SP_LEVEL_DEAD`.
  - What remains is a reader that read the leaf before the unlink, comparing the leaf's fence bytes just before its validation fails. If the bytes are freed early, that comparison reads freed memory.
  - The grace period exists for this, and the window is too narrow even for AddressSanitizer here.
- **`ebr-enter-unfenced`** is a StoreLoad reordering, the one reordering x86 does. The window is a store-buffer drain, and a pause put inside it would drain the buffer and close it, so testing does not reach it. GenMC (`test/model-checking/epoch_reclamation.c`) catches it in under a second, even under x86's TSO.
- **`key-publish-relaxed`** is an ordering that x86 gives anyway. On x86 only ThreadSanitizer sees it, and only when the two accesses happen to meet while it watches. GenMC (`key_publication.c`) catches it under every memory model.
- **`value-store-relaxed`** turned out to be harmless under C11, which GenMC (`record_publication.c`) shows. A reader dereferences a record only after its version validates, and the version lock's fences already order the record before that. ThreadSanitizer reports it because its build drops those fences. The release stays, free on x86, so that ThreadSanitizer sees the order.

## Limits

- A mutation is a guess at a bug. Surviving bugs that look like none of these are not ruled out.
- On x86, a pass says nothing about memory order. `test/model-checking/` checks the lock-free protocols under the C11 and IMM models instead, which shows that every fence and acquire / release they hold is needed (or, for the value stores, not).
- Mutations that change results only under rare timing are caught by chance: three seeds per mutation found them here. More seeds would find more.
