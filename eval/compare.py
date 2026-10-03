#!/usr/bin/env python3
"""
compare.py -- read the TSV files written by `eval --tsv` and either
  compare.py A.tsv B.tsv ...           print the models side by side, with a scorecard, or
  compare.py --check BASE.tsv NEW.tsv  fail (exit 1) if NEW regressed against BASE.

Row key: (scenario, phase). See eval/README.md for the columns and the standard.
Cache gains are relative to the nop model at the same cache size: nop.tsv must be among the
files (side by side), or next to NEW.tsv (--check); without it they are left out.
"""
import csv, math, os, sys
from collections import OrderedDict

MIN_GETS = 2000           # phases with fewer gets say nothing about read hit rates
TARGET_NEAR = {"easy": 95.0, "medium": 85.0, "hard": 70.0}
HARMFUL = 0.98            # gain below this: the hint costs more than having no hint at all

# regression tolerances for --check
TOL_NEAR   = 1.0          # percentage points of get_near
TOL_VISITS = 0.03         # relative increase of visits per operation
TOL_BYTES  = 0.10         # relative increase of table bytes per leaf
MISS_EPS   = 0.01         # misses/op added to both sides of a cache gain: phases that hardly miss at all
                          # (a hot window that fits the cache) must not swing on thousandths of a miss

CACHES = ("0.2", "1", "4")   # cache sizes, percent of the full index (eval.c CACHE_PERMILLE)


def load(path):
    rows = OrderedDict()
    with open(path) as f:
        for r in csv.DictReader(f, delimiter="\t"):
            for k in r:
                if k not in ("scenario", "phase", "model", "class") and r[k] is not None:
                    r[k] = float(r[k])
            rows[(r["scenario"], r["phase"])] = r
    return rows


def geomean(xs):
    xs = [x for x in xs if x > 0]
    return math.exp(sum(math.log(x) for x in xs) / len(xs)) if xs else 0.0


def has_cache(rows):
    return "miss_" + CACHES[0] in next(iter(rows.values()))


def miss_gain(r, nop, c):
    """nop's cache misses per operation over the model's, same phase and cache size"""
    b = nop.get((r["scenario"], r["phase"])) if nop else None
    if b is None or not has_cache({0: r}):
        return None
    return (b["miss_" + c] + MISS_EPS) / (r["miss_" + c] + MISS_EPS)


def cache_line(name, rows, nop):
    if not nop or not has_cache(rows) or not has_cache(nop):
        return
    line = "%-8s cache gain(geomean, reference)" % name
    harmful = set()
    for c in CACHES:
        gs = [miss_gain(r, nop, c) for r in rows.values()]
        gs = [g for g in gs if g is not None]
        line += "  %s%% %.3f" % (c, geomean([min(g, 1e3) for g in gs]))
        for k, r in rows.items():
            g = miss_gain(r, nop, c)
            if g is not None and g < HARMFUL:
                harmful.add(k)
    line += "  | more misses than nop: %d/%d phases  (reference only)" % (len(harmful), len(rows))
    print(line)


def scorecard(name, rows, nop=None):
    by_class = {}
    below = 0
    worst = None
    for (s, p), r in rows.items():
        by_class.setdefault(r["class"], []).append(r["gain"])
        if r["get_n"] >= MIN_GETS:
            if r["get_near"] + 1e-9 < TARGET_NEAR[r["class"]]:
                below += 1
            if worst is None or r["get_near"] < worst[0]:
                worst = (r["get_near"], s, p)
    harmful = sum(1 for r in rows.values() if r["gain"] < HARMFUL)
    allg = [r["gain"] for r in rows.values()]
    line = "%-8s gain(geomean) %.3f" % (name, geomean(allg))
    for c in ("easy", "medium", "hard"):
        if c in by_class:
            line += "  %s %.3f" % (c, geomean(by_class[c]))
    n_read = sum(1 for r in rows.values() if r["get_n"] >= MIN_GETS)
    line += "  | harmful phases %d/%d" % (harmful, len(rows))
    line += "  | below target %d/%d" % (below, n_read)
    if worst:
        line += "  | worst get_near %.1f%% (%s / %s)" % worst
    print(line)
    cache_line(name, rows, nop)


def side_by_side(paths):
    models = OrderedDict()
    for p in paths:
        rows = load(p)
        models[next(iter(rows.values()))["model"]] = rows
    keys = list(next(iter(models.values())).keys())
    nop = models.get("nop")
    cache = nop is not None and has_cache(nop) and all(has_cache(r) for r in models.values())
    hdr = "%-18s %-18s %-6s" % ("scenario", "phase", "class")
    for m in models:
        hdr += " | %-8s near  miss loads visits gain B/leaf" % m
        if cache:
            hdr += "  up%% m/op@1%% cgain " + "/".join(CACHES)
    print(hdr)
    for k in keys:
        first = next(iter(models.values()))[k]
        line = "%-18s %-18s %-6s" % (k[0], k[1], first["class"])
        for m, rows in models.items():
            r = rows.get(k)
            if not r:
                line += " | " + " " * 56
                continue
            mark = " "
            if r["get_n"] >= MIN_GETS and r["get_near"] + 1e-9 < TARGET_NEAR[r["class"]]:
                mark = "!"
            gm = "*" if r["gain"] < HARMFUL else " "
            line += " | %-8s %5.1f%s %5.1f %5.2f %6.2f %4.2f%s%5.1f" % ("", r["get_near"], mark, r["get_miss"], r["loads"], r["visits"], r["gain"], gm, r["bytes_per_leaf"])
            if cache:
                gs = [miss_gain(r, nop, c) for c in CACHES]
                cm = "*" if any(g is not None and g < HARMFUL for g in gs) else " "
                line += " %4.1f %6.2f %s%s" % (r["up"], r["miss_1"], "/".join("%.2f" % min(g, 99) for g in gs), cm)
        print(line)
    print()
    for m, rows in models.items():
        scorecard(m, rows, nop if cache else None)
    print("\n'!' = get within one hop is below the class target (easy %.0f%%, medium %.0f%%, hard %.0f%%)" %
          (TARGET_NEAR["easy"], TARGET_NEAR["medium"], TARGET_NEAR["hard"]))
    print("'*' = gain below %.2f: the model makes that phase slower than no hint at all" % HARMFUL)
    if cache:
        print("cache: up%% = landings that started above the leaves; m/op@1%% = cache misses per operation with a cache of 1%% of the\n"
              "       index; cgain = nop's misses / the model's, caches of %s %% of the index; '*' after it: below %.2f at some size"
              % (", ".join(CACHES), HARMFUL))


def check(base_path, new_path):
    base, new = load(base_path), load(new_path)
    bad = []
    for k, b in base.items():
        n = new.get(k)
        if n is None:
            bad.append("%s / %s: missing in the new run" % k)
            continue
        if b["get_n"] >= MIN_GETS and n["get_near"] < b["get_near"] - TOL_NEAR:
            bad.append("%s / %s: get_near %.1f%% -> %.1f%%" % (k + (b["get_near"], n["get_near"])))
        if n["visits"] > b["visits"] * (1 + TOL_VISITS) + 0.01:
            bad.append("%s / %s: visits/op %.3f -> %.3f" % (k + (b["visits"], n["visits"])))
        if n["bytes_per_leaf"] > b["bytes_per_leaf"] * (1 + TOL_BYTES) + 1.0:
            bad.append("%s / %s: table bytes per leaf %.1f -> %.1f" % (k + (b["bytes_per_leaf"], n["bytes_per_leaf"])))
    nop_path = os.path.join(os.path.dirname(new_path) or ".", "nop.tsv")
    nop = load(nop_path) if os.path.exists(nop_path) else None
    scorecard("base", base, nop)
    scorecard("new", new, nop)
    if bad:
        print("\nREGRESSIONS (%d):" % len(bad))
        for b in bad:
            print("  " + b)
        return 1
    print("\nno regressions against the baseline")
    return 0


if __name__ == "__main__":
    a = sys.argv[1:]
    if len(a) == 3 and a[0] == "--check":
        sys.exit(check(a[1], a[2]))
    if a:
        side_by_side(a)
    else:
        print(__doc__)
