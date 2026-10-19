#!/usr/bin/env python3
"""
ablation.py -- what each of zloc's mechanisms earns (make ablation; the mechanisms: src/base/config.h).

  ablation.py [--hw] [--repeat K] [--out eval/out/ablation.tsv]

Builds zloc once with everything on and once per mechanism with that one turned off (-DSP_ZLOC_OFF),
then:

  eval   the landing scenarios of eval/eval.c, all variants side by side (single-threaded and
         deterministic: the counts do not depend on the machine). Per variant: the geometric mean of the
         gain over nop (all phases, and per class), how many phases lose more than 5% of it against all
         on, the worst share of gets within one hop, and the mean table bytes per leaf.
  --hw   real hardware: the dynamic scenarios of eval/bench.c (10M keys, single-threaded, every
         operation timed) and, for the lens, sbench's shared-prefix strings; the median of K runs,
         interleaved. Throughput and the slowest operation are what a mechanism may change.
"""
import argparse, csv, math, os, statistics, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

MECHS = ["REPAIR", "DEEPEN", "REFIT", "COPY", "EVENTS", "LENS", "NEXT", "CROWDED", "RELAY", "SUBTABLES", "REGROW", "SEGMENT"]
VARIANTS = ["all"] + MECHS                       # "all": every mechanism on; else the one turned off
SCENARIOS = [("append", "pareto"), ("append", "timestamp"), ("churn", "uniform"), ("shift", "cluster"), ("window", "timestamp")]


def off_flag(v):
    return "-DSP_ZLOC_OFF=0" if v == "all" else "-DSP_ZLOC_OFF=SP_ZLOC_MECH_" + v


def make(btag, extra, target):
    subprocess.run(["make", "--no-print-directory", "MODE=release", "BTAG=" + btag, "EXTRA=" + extra, target],
                   check=True, stdout=subprocess.DEVNULL)


def run_eval(v):
    tsv = "build/release-abl-%s/eval.tsv" % v
    subprocess.run(["build/release-abl-%s/eval" % v, "--tsv", tsv], check=True, stdout=subprocess.DEVNULL)
    with open(tsv) as f:
        return {(r["scenario"], r["phase"]): r for r in csv.DictReader(f, delimiter="\t")}


def geomean(xs):
    return math.exp(sum(math.log(x) for x in xs) / len(xs))


def eval_table():
    for v in VARIANTS:
        make("-abl-" + v, "-DSP_FEAT_METER=1 -DSP_HINT=SP_HINT_ZLOC " + off_flag(v), "build/release-abl-%s/eval" % v)
    with ThreadPoolExecutor(len(VARIANTS)) as ex:
        res = dict(zip(VARIANTS, ex.map(run_eval, VARIANTS)))
    base = res["all"]
    rows = []
    for v in VARIANTS:
        phases = res[v]
        gains = {"all": [], "easy": [], "medium": [], "hard": []}
        worse = 0
        for key, r in phases.items():
            g = float(r["gain"])
            gains["all"].append(g)
            gains[r["class"]].append(g)
            worse += g < 0.95 * float(base[key]["gain"])
        near = min(float(r["get_near"]) for r in phases.values() if int(r["get_n"]) > 0)
        bpl = statistics.mean(float(r["bytes_per_leaf"]) for r in phases.values())
        rows.append([v] + ["%.3f" % geomean(gains[c]) for c in ("all", "easy", "medium", "hard")] +
                    [str(worse), "%.1f" % near, "%.1f" % bpl])
    return ["off", "gain", "easy", "medium", "hard", "phases_worse_5pct", "worst_get_near", "bytes_per_leaf"], rows


def hw_table(repeat):
    for v in VARIANTS:
        make("-ablhw-" + v, "-DSP_HINT=SP_HINT_ZLOC " + off_flag(v), "build/release-ablhw-%s/bench" % v)
    for v in ("all", "LENS"):                     # the lens matters only for keys that share a prefix
        lib = "build/release-ablhw-%s/libsignpost.a" % v
        make("-ablhw-" + v, "-DSP_HINT=SP_HINT_ZLOC " + off_flag(v), lib)
        subprocess.run(["g++", "-std=c++17", "-O3", "-march=native", "-DXB_SIGNPOST", "-Iinclude", "eval/ext/sbench.cpp",
                        lib, "-lpthread", "-o", "build/release-ablhw-%s/sbench" % v], check=True)
    mops = {}                                     # (variant, workload) -> [Mops], [slowest us]
    for _ in range(repeat):
        for scen, dist in SCENARIOS:
            for v in VARIANTS:
                out = subprocess.run(["build/release-ablhw-%s/bench" % v, "--scenario", scen, "--dist", dist,
                                      "--n", "10000000", "--ops", "10000000", "--lat"],
                                     check=True, capture_output=True, text=True).stdout.split("\t")
                m = mops.setdefault((v, scen + "/" + dist), ([], []))
                m[0].append(float(out[8]))
                m[1].append(float(out[-1]))
        for v in ("all", "LENS"):
            out = subprocess.run(["build/release-ablhw-%s/sbench" % v, "--index", "zloc", "--dist", "prefix",
                                  "--len", "64", "--n", "10000000"], check=True, capture_output=True, text=True).stdout.split("\t")
            m = mops.setdefault((v, "strings/prefix64 get"), ([], []))
            m[0].append(float(out[5]))
            m[1].append(0.0)
    rows = []
    for (v, w), (ms, slow) in sorted(mops.items(), key=lambda kv: (kv[0][1], VARIANTS.index(kv[0][0]))):
        base = statistics.median(mops[("all", w)][0])
        rows.append([w, v, "%.2f" % statistics.median(ms), "%+.1f%%" % (100 * (statistics.median(ms) / base - 1)),
                     "%.0f" % statistics.median(slow)])
    return ["workload", "off", "mops", "vs_all", "slowest_us"], rows


def show(header, rows, out):
    widths = [max(len(str(x)) for x in col) for col in zip(header, *rows)]
    for r in [header] + rows:
        print("  ".join(str(x).rjust(w) for x, w in zip(r, widths)))
    out.write("\t".join(header) + "\n")
    for r in rows:
        out.write("\t".join(r) + "\n")
    out.write("\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--hw", action="store_true")
    ap.add_argument("--repeat", type=int, default=3)
    ap.add_argument("--out", default="eval/out/ablation.tsv")
    a = ap.parse_args()
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    with open(a.out, "w") as out:
        print("== eval: landings, each mechanism off in turn")
        show(*eval_table(), out)
        if a.hw:
            print("\n== real hardware (median of %d)" % a.repeat)
            show(*hw_table(a.repeat), out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
