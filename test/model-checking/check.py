#!/usr/bin/env python3
"""
check.py -- run the GenMC models (README.md) on the real headers and sources of src/, under three memory
models: TSO (x86), RC11 (the C11 model) and IMM (close to ARM and POWER). Then the same with one
weakening at a time (a fence or an acquire / release dropped), which each model must catch: a model that
passes on broken code checks nothing. A few weakenings are harmless by design and must pass.

Verdicts are RC11's and IMM's: the C language's model, and one of weak hardware. TSO is printed alongside
for what x86 alone would show; GenMC's TSO orders atomic accesses only, not plain ones (a record's
contents), so it is no verdict on code that publishes plain data.

    python3 test/model-checking/check.py [--image genmc/genmc] [MODEL ...]

Needs Docker and GenMC's image (docker pull genmc/genmc). The sources are copied to a scratch directory,
so a weakening never touches the working tree.
"""
import argparse, os, shutil, subprocess, sys, tempfile, time

MEMORY_MODELS = ["tso", "rc11", "imm"]
JUDGED        = ["rc11", "imm"]

# model file -> extra compiler flags, extra GenMC flags
MODELS = {
    "version_lock.c":      ([], []),
    "key_publication.c":   ([], []),
    "record_publication.c": ([], ["--unroll=4"]),
    "update_lock.c":       ([], ["--unroll=4"]),
    "epoch_reclamation.c": (["-DSP_MAX_THREADS=2", "-DSP_EBR_SCAN=1"], ["--unroll=6"]),
}

# (name, model, file, old, new, what it breaks); a name starting with "harmless-" must pass under RC11 and IMM
WEAKENINGS = [
    ("valid-no-fence", "version_lock.c", "src/base/lock.h",
     "    vl_noise();\n    VL_FENCE(__ATOMIC_ACQUIRE);", "    vl_noise();",
     "vl_valid without its acquire fence: the data loads may sink below the validating load"),
    ("upgrade-no-fence", "version_lock.c", "src/base/lock.h",
     "    VL_FENCE(__ATOMIC_RELEASE);\n    vl_noise();", "    vl_noise();",
     "vl_upgrade without its release fence: a data store may be seen before the lock bit"),
    ("unlock-relaxed", "version_lock.c", "src/base/lock.h",
     "    __atomic_store_n(l, v + 1, __ATOMIC_RELEASE);", "    __atomic_store_n(l, v + 1, __ATOMIC_RELAXED);",
     "vl_unlock's store relaxed: the new version may be seen before the data"),
    ("key-load-relaxed", "key_publication.c", "src/base/key.h",
     "__atomic_load_n(&(f).pl, __ATOMIC_ACQUIRE)})", "__atomic_load_n(&(f).pl, __ATOMIC_RELAXED)})",
     "sp_key_rd's pointer word relaxed (a race ThreadSanitizer once found, reader side)"),
    ("key-store-relaxed", "key_publication.c", "src/base/key.h",
     "__atomic_store_n(&(f).pl, sp_kw_.pl, __ATOMIC_RELEASE);", "__atomic_store_n(&(f).pl, sp_kw_.pl, __ATOMIC_RELAXED);",
     "sp_key_wr's pointer word relaxed (the same race, writer side)"),
    ("harmless-insert-value-relaxed", "record_publication.c", "src/node/settle.h",
     "    SP_WR_REL(node_vals_w(n, width)[num].val, val);         /* release: as node_insert_at */",
     "    SP_WR(node_vals_w(n, width)[num].val, val);",
     "node_leaf_append stores the value relaxed: harmless, an insert bumps the version, and a reader that validated "
     "it is ordered after the unlock by vl_valid's fence"),
    ("update-value-relaxed", "record_publication.c", "test/model-checking/record_publication.c",
     "        SP_WR_REL(node_vals(leaf, NULL)[0].val, value);      /* as leaf_put's update */",
     "        SP_WR(node_vals(leaf, NULL)[0].val, value);",
     "an update stores the value relaxed (the mirror of put.c's): the version is not written, so nothing else "
     "orders the record's contents before the value a reader may read"),
    ("quiesce-by-load", "update_lock.c", "src/node/layout.h",
     "    while (__atomic_fetch_or(node_ulock(n), 0, __ATOMIC_SEQ_CST)) vl_spin(&spins);",
     "    while (__atomic_load_n(node_ulock(n), __ATOMIC_ACQUIRE)) vl_spin(&spins);",
     "node_leaf_quiesce reads the update lock with a load: it may see the lock free while an update that "
     "saw the old version is about to store (store buffering), and the update is lost"),
    ("ulock-give-relaxed", "update_lock.c", "src/node/layout.h",
     "static inline void node_ulock_give(node_t *n) { __atomic_store_n(node_ulock(n), 0, __ATOMIC_RELEASE); }",
     "static inline void node_ulock_give(node_t *n) { __atomic_store_n(node_ulock(n), 0, __ATOMIC_RELAXED); }",
     "giving the update lock back relaxed: a writer that then finds it free may move the old value"),
    ("harmless-ulock-take-acq-rel", "update_lock.c", "src/node/layout.h",
     "    while (__atomic_exchange_n(u, 1, __ATOMIC_SEQ_CST))",
     "    while (__atomic_exchange_n(u, 1, __ATOMIC_ACQ_REL))",
     "taking the update lock acq_rel, not seq_cst: harmless, the argument rests on the lock's own modification "
     "order (an exchange after the writer's RMW reads from it), not on the single total order"),
    ("ebr-enter-unfenced", "epoch_reclamation.c", "src/mem/mem.h",
     "        __atomic_store_n(&s->state, (e << 1) | 1, __ATOMIC_SEQ_CST);\n        uint64_t g = __atomic_load_n(&ebr_epoch, __ATOMIC_SEQ_CST);",
     "        __atomic_store_n(&s->state, (e << 1) | 1, __ATOMIC_RELEASE);\n        uint64_t g = __atomic_load_n(&ebr_epoch, __ATOMIC_ACQUIRE);",
     "ebr_enter: release store, acquire load (x86: no mfence, the store may wait behind the load)"),
    ("free-an-epoch-early", "epoch_reclamation.c", "src/mem/ebr.c",
     "        if (local->garbage[bucket].head && local->garbage[bucket].ep + 2 <= now) {",
     "        if (local->garbage[bucket].head && local->garbage[bucket].ep + 1 <= now) {",
     "reclaim frees what was retired one epoch ago, not two (a logic error: every model must catch it)"),
]


def run_genmc(image, root, model, memory_model):
    flags, genmc_flags = MODELS[model]
    command = ["docker", "run", "--rm", "-v", "%s:/w" % root, "-w", "/w", image, "genmc", "--" + memory_model,
               "--disable-warn-on-unfreed-memory"] + genmc_flags + ["--", "-Isrc", "-Iinclude", "-DSP_NO_PAUSE"] + flags + \
              ["test/model-checking/" + model]
    started = time.time()
    try:
        out = subprocess.run(command, capture_output=True, text=True, timeout=1800).stdout
    except subprocess.TimeoutExpired:
        return "timeout", "", time.time() - started
    executions = next((l.split(":")[1].strip() for l in out.splitlines() if "complete executions" in l), "?")
    if "No errors were detected" in out: verdict = "ok"
    elif "Error" in out:                 verdict = "ERROR"
    else:                                verdict = "did not run"
    detail = next((l for l in out.splitlines() if l.startswith("Error")), "") or out.strip().splitlines()[-1:] or [""]
    return verdict, executions if verdict == "ok" else (detail if isinstance(detail, str) else detail[0]), time.time() - started


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--image", default="genmc/genmc")
    parser.add_argument("models", nargs="*")
    args = parser.parse_args()
    repo = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True, check=True).stdout.strip()
    models = args.models or list(MODELS)
    failures = 0
    with tempfile.TemporaryDirectory() as scratch:
        def copy_tree():
            root = os.path.join(scratch, "tree")
            shutil.rmtree(root, ignore_errors=True)
            for part in ("src", "include", "test/model-checking"):
                shutil.copytree(os.path.join(repo, part), os.path.join(root, part))
            return root
        for model in models:
            print("== %s" % model, flush=True)
            root = copy_tree()
            for mm in MEMORY_MODELS:
                verdict, detail, seconds = run_genmc(args.image, root, model, mm)
                good = verdict == "ok"
                failures += not good and mm in JUDGED
                print("   %-30s %-5s %-6s %6.1f s  %s" % ("as it is", mm, verdict, seconds,
                      ("%s executions" % detail) if good else detail), flush=True)
            for name, target, path, old, new, what in WEAKENINGS:
                if target != model:
                    continue
                root = copy_tree()
                source = open(os.path.join(root, path)).read()
                if source.count(old) != 1:
                    print("   %-30s does not apply any more (%d matches in %s)" % (name, source.count(old), path))
                    failures += 1
                    continue
                open(os.path.join(root, path), "w").write(source.replace(old, new))
                caught = []
                for mm in MEMORY_MODELS:
                    verdict, detail, seconds = run_genmc(args.image, root, model, mm)
                    if verdict == "ERROR" and mm in JUDGED: caught.append(mm)
                    print("   %-30s %-5s %-6s %6.1f s  %s" % (name, mm, "caught" if verdict == "ERROR" else verdict, seconds,
                          detail if verdict == "ERROR" else ""), flush=True)
                if name.startswith("harmless-"):
                    if caught:
                        failures += 1
                        print("   %-30s should be harmless, but fails under %s: %s" % (name, ", ".join(caught), what))
                elif not caught:
                    failures += 1
                    print("   %-30s NOT CAUGHT under any model: %s" % (name, what))
    print("\n%s" % ("every model passes as it is, every weakening is caught, every harmless one passes" if not failures else "%d problem(s)" % failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
