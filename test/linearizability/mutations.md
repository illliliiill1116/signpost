# Mutation testing

How strong is `make linearizability`? A pass only means something if the suite fails on a broken tree. `mutations.py` plants one known concurrency bug at a time in a copy of the tree (a git worktree of HEAD under `build/`), runs the whole suite on it, and records whether the suite failed. A planted bug that passes has **survived**: the suite would miss a bug like it.

```bash
make linearizability-mutations
```

That runs every mutation on the release build, three seeds each, in about 45 minutes. `python3 test/linearizability/mutations.py --mode tsan --seeds "1 2" NAME ...` runs chosen mutations under a sanitizer.

Every mutation is an exact text replacement in `src/`. If its text is no longer in the source, the tool says so, and the mutation needs updating. The **controls** are changes that are harmless by design. They must survive; a suite that fails one raises false alarms.

## Results (2026-10-20, Ryzen 7 9800X3D, WSL2)

"First suite" is the suite as of e9b6478: no schedule noise, every tree filled before recording, scans observing only the current round's keys. "Now" is the suite as it is.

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
| `ebr-enter-unfenced` | `ebr_enter`: release store and acquire load instead of seq_cst (x86: no `mfence`) | survived | survived | (tsan, asan: no) |
| `scan-no-validate` | scan: a leaf's copy used without validating it | caught | caught | scan order |
| `key-publish-relaxed` | key fields: the pointer word relaxed (the race fixed in 37db9ee) | survived | survived | tsan: once in three runs |
| `value-store-relaxed` | insert: the value stored relaxed | survived | survived | tsan |
| `control-no-on-shift` | CONTROL: the model is not told of a shift left | survived | survived | (must survive) |
| `control-scan-chain-check` | CONTROL: scan does not check that the next leaf starts where the last ended | survived | survived | (must survive) |
| `control-put-revalidate` | CONTROL: put does not validate before upgrading | survived | survived | (must survive) |

**8 of 18 caught at first, 14 of 18 now; no control failed.**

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

**One check is redundant: `control-scan-chain-check`.**
- The scan checks that each next leaf starts where the last one ended. That can never fail.
  - The scan loads next's version before it validates the current leaf, and a leaf's hi equals its next's lo whenever both are unlocked: split, shift and unlink change both fences under both locks.
  - So once the version checks pass, next's lo is the current leaf's hi.
- Removing the check is harmless, so it became a control.

**What survives, and why.**
- **`node-freed-now`** only breaks memory safety, never a result.
  - Every path to an unlinked leaf is closed: hand-over-hand descents fail their validation, and hint landings reject `SP_LEVEL_DEAD`.
  - What remains is a reader that read the leaf before the unlink, comparing the leaf's fence bytes just before its validation fails. If the bytes are freed early, that comparison reads freed memory.
  - The grace period exists for this, and the window is too narrow even for AddressSanitizer here.
- **`ebr-enter-unfenced`** is a StoreLoad reordering, the one reordering x86 does. The window is a store-buffer drain, and a pause put inside it would drain the buffer and close it. Testing does not reach it. A model checker (GenMC) over `ebr_enter` and `try_advance` would.
- **`key-publish-relaxed` and `value-store-relaxed`** are orderings that x86 gives anyway. On x86 only ThreadSanitizer can see them, and only when the two accesses happen to meet while it watches. A weakly ordered machine (ARM) would show them for real.

## Limits

- A mutation is a guess at a bug. Surviving bugs that look like none of these are not ruled out.
- On x86, a pass says nothing about memory order. That needs ARM hardware or a model checker.
- Mutations that change results only under rare timing are caught by chance: three seeds per mutation found them here. More seeds would find more.
