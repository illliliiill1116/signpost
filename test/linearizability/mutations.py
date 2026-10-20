#!/usr/bin/env python3
"""
mutations.py -- how strong is make linearizability? Plant one known concurrency bug at a time in a copy of
the tree (a git worktree of HEAD under build/), run the suite on it, and see whether it fails. A planted
bug that passes ("survived") is a bug the suite would miss. mutations.md has the results and what they
taught.

    python3 test/linearizability/mutations.py [--mode release|tsan|asan] [--seeds "1 2 3"] [NAME ...]

Every mutation is an exact text replacement; one whose text is no longer in the source says so (the code
moved on: update it). The controls are changes that are harmless by design and must survive: a suite
that fails them raises false alarms.
"""
import argparse, os, shutil, subprocess, sys, time

MUTATIONS = [
    # ---- readers: validation ----
    ("get-no-validate", "get: the leaf is not validated after the lookup", "src/tree/get.c",
     "    if (!vl_valid(&leaf->ctrl, v)) return LEAF_RETRY;\n    return found;",
     "    return found;"),
    ("step-down-one-check", "step_down: the parent is validated once, not again after the child's version is read", "src/tree/walk.h",
     "    *child_version = vl_load(&child->ctrl);\n    if (!vl_valid(&n->ctrl, v)) return NULL;               /* ... and still was when child's version was taken */",
     "    *child_version = vl_load(&child->ctrl);"),
    ("step-right-no-check", "step_right: n is not validated after next's version is read", "src/tree/walk.h",
     "    *next_version = vl_load(&next->ctrl);\n    if (!vl_valid(&n->ctrl, v)) return NULL;               /* hi and next were n's when next was read */",
     "    *next_version = vl_load(&next->ctrl);\n    (void)v;"),
    ("descend-no-right-walk", "descend: never steps right past a node's hi", "src/tree/walk.h",
     "            if (right < 0) goto restart;\n            if (!right) break;",
     "            if (right < 0) goto restart;\n            break;"),
    ("land-no-lo-check", "landing: the candidate's lo is not compared with the key (the valid-start lemma)", "src/tree/walk.h",
     "            (candidate && node_fence_le_opt(n, v, &n->lo, key) != 1))  /* above key, or unreadable */",
     "            (candidate && 0))"),
    ("fast-path-no-fences", "fast path: the leaf the model names is used without checking its fences", "src/tree/walk.h",
     "    if (__builtin_expect(!(lo_head < key.h && key.h < hi_head), 0)) {",
     "    if (0 && !(lo_head < key.h && key.h < hi_head)) {"),
    ("dead-not-marked", "unlink: the unlinked leaf is not marked dead", "src/tree/del.c",
     "    SP_WR(dead->level, SP_LEVEL_DEAD);\n", ""),
    # ---- writers: versions ----
    ("insert-quiet", "insert: the leaf's version is not bumped", "src/tree/put.c",
     "    node_insert_at(leaf, pos, key, (slot_t){.val = val}, kf);\n    vl_unlock(&leaf->ctrl);",
     "    node_insert_at(leaf, pos, key, (slot_t){.val = val}, kf);\n    vl_abort(&leaf->ctrl, v);"),
    ("delete-quiet", "delete: the leaf's version is not bumped", "src/tree/del.c",
     "    node_remove_at(leaf, pos, t->kf);                   /* pos is exact: the version is what we read */\n    vl_unlock(&leaf->ctrl);",
     "    node_remove_at(leaf, pos, t->kf);\n    vl_abort(&leaf->ctrl, v);"),
    ("shift-neighbour-quiet", "shift: the neighbour's version is not bumped", "src/tree/shift.c",
     "        __atomic_fetch_add(&t->shifted, 1, __ATOMIC_RELAXED);\n        unlock_nodes(locks, 3);",
     "        __atomic_fetch_add(&t->shifted, 1, __ATOMIC_RELAXED);\n        vl_unlock(&leaf->ctrl); vl_abort(&nb->ctrl, nb_version); vl_unlock(&parent->ctrl);"),
    ("split-leaf-quiet", "split: the split leaf's version is not bumped", "src/tree/split.c",
     "    for (int i = top; i >= 0; i--) vl_unlock(&path[i]->ctrl);\n    return 1;",
     "    for (int i = top; i >= 1; i--) vl_unlock(&path[i]->ctrl);\n    vl_abort(&path[0]->ctrl, versions[0]);\n    return 1;"),
    ("unlink-parent-quiet", "unlink: the parent's version is not bumped", "src/tree/del.c",
     "    __atomic_fetch_add(&t->unlinked, 1, __ATOMIC_RELAXED);\n    unlock_nodes(locks, 3);",
     "    __atomic_fetch_add(&t->unlinked, 1, __ATOMIC_RELAXED);\n    vl_unlock(&dead->ctrl); vl_unlock(&left->ctrl); vl_abort(&parent->ctrl, versions[1]);"),
    # ---- reclamation ----
    ("node-freed-now", "unlink: the dead leaf is freed at once, without a grace period", "src/tree/del.c",
     "    node_retire(dead);", "    node_release(dead);"),
    ("record-freed-now", "sp_retire frees at once, without a grace period", "src/tree/tree.c",
     "    ebr_retire_val(val, free_fn);", "    free_fn(val);"),
    ("ebr-enter-unfenced", "ebr_enter: the slot's store release, the epoch's re-read acquire (x86: no mfence)", "src/mem/mem.h",
     "        __atomic_store_n(&s->state, (e << 1) | 1, __ATOMIC_SEQ_CST);\n        uint64_t g = __atomic_load_n(&ebr_epoch, __ATOMIC_SEQ_CST);",
     "        __atomic_store_n(&s->state, (e << 1) | 1, __ATOMIC_RELEASE);\n        uint64_t g = __atomic_load_n(&ebr_epoch, __ATOMIC_ACQUIRE);"),
    # ---- scans ----
    ("scan-no-validate", "scan: a leaf's copy is used without validating its version", "src/tree/scan.c",
     "        if (!vl_valid(&leaf->ctrl, v) || (chained && !sp_key_eq(lo, cur))) {",
     "        if (chained && !sp_key_eq(lo, cur)) {"),
    # ---- keys that tie: heads and prefixes (trees with key_of) ----
    ("unlink-no-widen", "unlink: the left leaf's range widens but its heads keep their prefix", "src/tree/del.c",
     "        if (common < left->pfx) node_leaf_heads_widen(left, common);", "        (void)common;"),
    ("shift-no-widen", "shift: the moved heads keep the giving leaf's prefix", "src/tree/shift.c",
     "    if (t->kf && leaf->pfx > nb->pfx) {", "    if (0 && t->kf && leaf->pfx > nb->pfx) {"),
    ("fast-get-no-cover", "fast get: a key not found where the heads tie with the fences is taken as absent", "src/tree/get.c",
     "    if (r < 0 || (!r && kf && !land_leaf_covers(n, v, key))) return SLOW_PATH;", "    if (r < 0) return SLOW_PATH;"),
    ("leaf-tie-first-only", "leaf search: among entries whose tag and head equal the key's, only the first is compared", "src/node/search.h",
     "    return node_leaf_find_more_(n, v, num, key, kf, pos + 1);\n}",
     "    return 0 ? node_leaf_find_more_(n, v, num, key, kf, pos + 1) : num;\n}"),
    ("short-prefix-equal", "keys: of two keys of up to 8 bytes with equal heads, neither is shorter (\"ab\" == \"ab\\0\")", "src/base/key.h",
     "    return len_a < len_b ? -1 : len_a > len_b;   /* equal heads: the shorter is a prefix of the longer */", "    return 0;"),
    ("long-prefix-equal", "keys: a key longer than 8 bytes equals the longer keys it is a prefix of", "src/base/key.h",
     "    if (cmp) return cmp < 0 ? -1 : 1;\n    return len_a < len_b ? -1 : len_a > len_b;", "    if (cmp) return cmp < 0 ? -1 : 1;\n    return 0;"),
    ("pinf-by-head", "keys: a key whose first 8 bytes are 0xFF is taken for +infinity", "src/base/key.h",
     "static inline int            sp_key_pinf(sp_key_t k) { return (k.pl & SP_KEY_PINF_) != 0; }",
     "static inline int            sp_key_pinf(sp_key_t k) { return (k.pl & SP_KEY_PINF_) != 0 || k.h == ~(uint64_t)0; }"),
    ("heads-retaken-off-by-one", "leaf: heads taken again one byte past the new prefix", "src/node/mutate.h",
     "node_hd_set(n, width, i, node_hkey(node_record_key_(kf, vals[i].val), p, width));",
     "node_hd_set(n, width, i, node_hkey(node_record_key_(kf, vals[i].val), p + 1, width));"),
    # ---- memory order (x86 orders these anyway) ----
    ("key-publish-relaxed", "key fields: the pointer word relaxed (the race fixed in 37db9ee)", "src/base/key.h",
     "__atomic_load_n(&(f).pl, __ATOMIC_ACQUIRE)})", "__atomic_load_n(&(f).pl, __ATOMIC_RELAXED)})"),
    ("value-store-relaxed", "insert: the value stored relaxed (a record's contents not published)", "src/node/mutate.h",
     "    SP_WR_REL(node_slots_w(n, width)[pos].val, s.val);   /* release: its record visible to readers (the lock's fences give that too, but tsan drops them) */",
     "    SP_WR(node_slots_w(n, width)[pos].val, s.val);"),
    # ---- controls: harmless by design ----
    ("control-no-on-shift", "CONTROL: the model is not told of a shift left (harmless: the valid-start lemma)", "src/tree/shift.c",
     "            hint_on_shift(&t->hint, &ev);", "            (void)ev;"),
    ("control-scan-chain-check", "CONTROL: scan does not check that the next leaf starts where the last ended (harmless: "
     "next's version is taken before the leaf is validated, and a leaf's hi is its next's lo whenever both are unlocked)", "src/tree/scan.c",
     "        if (!vl_valid(&leaf->ctrl, v) || (chained && !sp_key_eq(lo, cur))) {",
     "        (void)lo; (void)chained;\n        if (!vl_valid(&leaf->ctrl, v)) {"),
    ("control-split-no-heads", "CONTROL: a split does not take new heads at the halves' longer prefixes (harmless: "
     "heads at a shorter prefix stay right)", "src/tree/split.c",
     "        node_leaf_heads_update(sibling, t->kf);\n        node_leaf_heads_update(n, t->kf);", "        (void)0;"),
    ("control-put-revalidate", "CONTROL: put does not validate before upgrading (harmless: the upgrade validates)", "src/tree/put.c",
     "        if (!vl_valid(&leaf->ctrl, v)) return LEAF_RETRY;\n        if (!found && num >= SP_CAP) return LEAF_FULL;",
     "        if (!found && num >= SP_CAP) return LEAF_FULL;"),
]

SIGNS = [("time limit reached", "hang"), ("NOT LINEARIZABLE", "checker"), ("sp_check", "sp_check"), ("FAIL ", "recorder"),
         ("ThreadSanitizer", "tsan"), ("AddressSanitizer", "asan"), ("Segmentation fault", "crash"), ("Aborted", "crash"),
         ("NO VERDICT", "no verdict")]


def verdict(returncode, output):
    for sign, name in SIGNS:
        if sign in output:
            return "caught (%s)" % name
    return "survived" if returncode == 0 else "caught (exit %d)" % returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mode", default="release")
    parser.add_argument("--seeds", default="1 2 3")
    parser.add_argument("names", nargs="*")
    args = parser.parse_args()
    repo = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True, check=True).stdout.strip()
    tree = os.path.join(repo, "build", "mutation-worktree")
    if os.path.exists(tree):
        subprocess.run(["git", "worktree", "remove", "--force", tree], cwd=repo)
    subprocess.run(["git", "worktree", "add", "--quiet", "--detach", tree, "HEAD"], cwd=repo, check=True)
    run = lambda command, timeout=None: subprocess.run(command, shell=True, cwd=tree, capture_output=True, text=True, timeout=timeout)
    caught = survived = controls_failed = 0
    try:
        for name, what, path, old, new in MUTATIONS:
            if args.names and name not in args.names:
                continue
            run("git checkout --quiet -- .")
            source = open(os.path.join(tree, path)).read()
            if source.count(old) != 1:
                print("%-24s does not apply any more (%d matches in %s): update it" % (name, source.count(old), path), flush=True)
                continue
            open(os.path.join(tree, path), "w").write(source.replace(old, new))
            started = time.time()
            result = run("make --no-print-directory MODE=%s LINEARIZABILITY_SEEDS='%s' linearizability 2>&1" % (args.mode, args.seeds), timeout=3600)
            outcome = verdict(result.returncode, result.stdout)
            where = ""
            for line in result.stdout.splitlines():
                if line.startswith("== "):
                    where = line[3:]
                elif outcome != "survived" and any(sign in line for sign, _ in SIGNS):
                    break
            control = name.startswith("control-")
            if control and outcome != "survived": controls_failed += 1
            elif not control and outcome == "survived": survived += 1
            elif not control: caught += 1
            print("%-24s %-18s %5.0f s  %s" % (name, outcome, time.time() - started, where if outcome != "survived" else what), flush=True)
    finally:
        subprocess.run(["git", "worktree", "remove", "--force", tree], cwd=repo)
    print("\n%d caught, %d survived; %d control(s) failed" % (caught, survived, controls_failed))
    return 1 if controls_failed else 0


if __name__ == "__main__":
    sys.exit(main())
