#!/usr/bin/env python3
"""
compare.py -- read the TSV files written by `eval --tsv` and either
  compare.py A.tsv B.tsv ...           print the models side by side, with a scorecard, or
  compare.py --check BASE.tsv NEW.tsv  fail (exit 1) if NEW regressed against BASE.

Row key: (scenario, phase). See eval/README.md for the columns and the standard.
"""
import csv, math, sys
from collections import OrderedDict

MIN_GETS = 2000           # phases with fewer gets say nothing about read hit rates
TARGET_NEAR = {"easy": 95.0, "medium": 85.0, "hard": 70.0}
HARMFUL = 0.98            # gain below this: the hint costs more than having no hint at all

# regression tolerances for --check
TOL_NEAR   = 1.0          # percentage points of get_near
TOL_VISITS = 0.03         # relative increase of visits per operation
TOL_BYTES  = 0.10         # relative increase of table bytes per leaf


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


def scorecard(name, rows):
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


def side_by_side(paths):
    models = OrderedDict()
    for p in paths:
        rows = load(p)
        models[next(iter(rows.values()))["model"]] = rows
    keys = list(next(iter(models.values())).keys())
    hdr = "%-18s %-18s %-6s" % ("scenario", "phase", "class")
    for m in models:
        hdr += " | %-8s near  miss loads visits gain B/leaf" % m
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
        print(line)
    print()
    for m, rows in models.items():
        scorecard(m, rows)
    print("\n'!' = get within one hop is below the class target (easy %.0f%%, medium %.0f%%, hard %.0f%%)" %
          (TARGET_NEAR["easy"], TARGET_NEAR["medium"], TARGET_NEAR["hard"]))
    print("'*' = gain below %.2f: the model makes that phase slower than no hint at all" % HARMFUL)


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
    scorecard("base", base)
    scorecard("new", new)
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
