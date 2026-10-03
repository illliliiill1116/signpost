#!/usr/bin/env python3
"""
perf.py -- what the hint models do on real hardware: throughput and hardware counters of the
scenarios of eval/bench.c (`bench --scenario`), single-threaded, per operation (make bench-perf).

  perf.py --models nop zoom zloc [--suite main|stress] [--n 20000000] [--ops R] [--repeat K] [--only substr] [--out file.tsv]

Each run builds the tree (not counted), then times and counts one scenario phase with `perf stat
--control` (bench.c enables the counters around that phase only). With --repeat K every run is done K
times and the median of each number is reported. The suite (SUITE below) covers reads (uniform, zipf,
skewed keys), ascending appends, churn and a drifting hot window. The stress suite (STRESS below, make bench-stress) adds what that one leaves out:
many threads, the latency of single operations (the stall of a rebuild), a 4x growth, a key set that moves
away entirely, and key sets built to be hard for tables (outlier, fractal, twoblock); its latency columns are
the 50/99/99.9/99.99th percentile in ns and the slowest operation in us. Per operation, it reports:

  cycles, instr       core cycles and instructions
  fill_l2 / l3 / dram demand loads that missed L1 and were filled from L2, from L3 (local CCX), from DRAM:
                      where the misses of the cache model (eval/cache.h) would have been served
  dtlb, walk          L1 data TLB misses, and of those the L2 TLB misses (page walks)

The event names are AMD Zen's (ls_dmnd_fills_from_sys.*, ls_l1_d_tlb_miss.*); on other CPUs pass
--events with the equivalents. Counters are multiplexed when there are more events than counters;
perf scales the counts, so treat the last digit as noise.
"""
import argparse, csv, io, os, subprocess, sys, tempfile

EVENTS = [
    ("cycles", "cycles"),
    ("instr", "instructions"),
    ("fill_l2", "ls_dmnd_fills_from_sys.local_l2"),
    ("fill_l3", "ls_dmnd_fills_from_sys.local_ccx"),
    ("fill_dram", "ls_dmnd_fills_from_sys.dram_io_all"),
    ("dtlb", "ls_l1_d_tlb_miss.all"),
    ("walk", "ls_l1_d_tlb_miss.all_l2_miss"),
]


# (scenario, distribution, query mode)
SUITE = [
    ("read",   "uniform",   "uniform"),
    ("read",   "uniform",   "zipf"),
    ("read",   "cluster",   "uniform"),
    ("read",   "loguni",    "uniform"),
    ("append", "timestamp", "latest"),
    ("append", "pareto",    "latest"),
    ("churn",  "uniform",   "uniform"),
    ("churn",  "cluster",   "uniform"),
    ("window", "cluster",   "uniform"),
]


# (scenario, distribution, query mode, threads); every row is timed per operation (--lat)
STRESS = [
    ("grow",   "uniform",   "uniform", 1),
    ("grow",   "cluster",   "uniform", 1),
    ("grow",   "loguni",    "uniform", 1),
    ("append", "pareto",    "latest",  1),
    ("shift",  "cluster",   "uniform", 1),
    ("read",   "outlier",   "uniform", 1),
    ("read",   "fractal",   "uniform", 1),
    ("read",   "twoblock",  "uniform", 1),
    ("churn",  "outlier",   "uniform", 1),
    ("read",   "uniform",   "uniform", 8),
    ("read",   "uniform",   "uniform", 16),
    ("churn",  "uniform",   "uniform", 8),
    ("grow",   "uniform",   "uniform", 8),
    ("append", "timestamp", "latest",  4),
    ("window", "cluster",   "uniform", 8),
]


TIMEOUT = 600   # seconds per run; a run that takes longer is reported as timed out (that is the result)


def run(model, scen, dist, q, n, ops, events, timeout=TIMEOUT, threads=1, lat=False):
    exe = "build/release-bench-%s/bench" % model
    with tempfile.TemporaryDirectory() as d:
        ctl, ack, out = os.path.join(d, "ctl"), os.path.join(d, "ack"), os.path.join(d, "out.csv")
        os.mkfifo(ctl)
        os.mkfifo(ack)
        env = dict(os.environ, SP_PERF_CTL=ctl, SP_PERF_ACK=ack)
        cmd = ["perf", "stat", "-x,", "-o", out, "--delay=-1", "--control", "fifo:%s,%s" % (ctl, ack),
               "-e", ",".join(e for _, e in events), "--",
               exe, "--scenario", scen, "--n", str(n), "--dist", dist, "--q", q, "--ops", str(ops),
               "--threads", str(threads)] + (["--lat"] if lat else [])
        try:
            p = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            return None
        if p.returncode:
            sys.exit("%s failed:\n%s" % (" ".join(cmd), p.stderr))
        line = p.stdout.strip().split("\t")          # bench's TSV line (bench.c, scenario mode)
        counts = {}
        for row in csv.reader(io.StringIO(open(out).read())):
            if len(row) < 3 or row[0].startswith("#") or not row[0].strip():
                continue
            name = row[2].split(":")[0]
            try:
                counts[name] = float(row[0])
            except ValueError:
                counts[name] = float("nan")             # <not counted> / <not supported>
    done = int(line[7])
    r = {"model": model, "scenario": scen, "dist": dist, "q": q, "n": n, "leaves": int(line[5]), "height": int(line[6]),
         "mops": float(line[8]), "B_leaf": float(line[9]), "rebuilds": int(line[10]), "repairs": int(line[11]),
         "threads": int(line[12]), "p50": float(line[13]), "p99": float(line[14]), "p999": float(line[15]),
         "p9999": float(line[16]), "max_us": float(line[17])}
    for short, ev in events:
        r[short] = counts.get(ev, float("nan")) / done
    return r


def median_run(model, scen, dist, q, n, ops, events, repeat, timeout=TIMEOUT, threads=1, lat=False):
    rs = [run(model, scen, dist, q, n, ops, events, timeout, threads, lat) for _ in range(repeat)]
    if any(r is None for r in rs):
        return None
    out = dict(rs[0])
    for k, v in out.items():
        if isinstance(v, (int, float)) and k not in ("n", "threads"):
            vals = sorted(r[k] for r in rs)
            out[k] = vals[len(vals) // 2]
    if repeat > 1:
        m = sorted(r["mops"] for r in rs)
        out["spread"] = (m[-1] - m[0]) / out["mops"] if out["mops"] else 0.0
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--models", nargs="+", default=["nop", "zoom", "zloc"])
    ap.add_argument("--suite", choices=["main", "stress"], default="main")
    ap.add_argument("--n", type=int, default=20000000)
    ap.add_argument("--ops", type=int, default=20000000)
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--timeout", type=int, default=TIMEOUT, help="seconds per run (default %(default)s)")
    ap.add_argument("--only", default="", help="run only the suite rows whose 'scenario/dist/q' (stress: '.../Tn') contains this")
    ap.add_argument("--out", default="")
    a = ap.parse_args()
    stress = a.suite == "stress"
    out_path = a.out or ("eval/out/stress.tsv" if stress else "eval/out/perf.tsv")
    suite = STRESS if stress else [r + (1,) for r in SUITE]

    cols = ["model", "scenario", "dist", "q", "threads", "n", "leaves", "height", "mops", "spread", "B_leaf", "rebuilds",
            "repairs"] + [s for s, _ in EVENTS] + (["p50", "p99", "p999", "p9999", "max_us"] if stress else [])
    rows = []
    if stress:
        print("%-28s %-6s %2s | %7s %5s %6s | %6s %6s %7s %8s %8s | %6s %7s %8s" %
              ("scenario/dist/q/threads", "model", "H", "Mops", "x nop", "spread", "p50ns", "p99ns", "p99.9ns", "p99.99ns",
               "max_us", "B/leaf", "rebuild", "repairs"))
    else:
        print("%-24s %-6s %2s | %7s %5s %6s | %7s %6s | %6s %6s %6s | %6s %6s | %6s %7s %8s" %
              ("scenario/dist/q", "model", "H", "Mops", "x nop", "spread", "cycles", "instr", "fillL2", "fillL3", "DRAM",
               "dTLB", "walk", "B/leaf", "rebuild", "repairs"))
    for scen, dist, q, threads in suite:
        name = "%s/%s/%s" % (scen, dist, q) + ("/T%d" % threads if stress else "")
        if a.only not in name:
            continue
        base = None
        for m in a.models:
            r = median_run(m, scen, dist, q, a.n, a.ops, EVENTS, a.repeat, a.timeout, threads, stress)
            if r is None:
                print("%-24s %-6s    | timed out after %d s (load + phase)" % (name, m, a.timeout), flush=True)
                rows.append({"model": m, "scenario": scen, "dist": dist, "q": q, "threads": threads, "n": a.n, "mops": 0.0})
                continue
            rows.append(r)
            if m == "nop":
                base = r["mops"]
            x = "%.2f" % (r["mops"] / base) if base else "-"
            spread = "%.1f%%" % (100 * r["spread"]) if "spread" in r else "-"
            if stress:
                print("%-28s %-6s %2d | %7.3f %5s %6s | %6.0f %6.0f %7.0f %8.0f %8.1f | %6.1f %7d %8d" %
                      (name, m, r["height"], r["mops"], x, spread, r["p50"], r["p99"], r["p999"], r["p9999"], r["max_us"],
                       r["B_leaf"], r["rebuilds"], r["repairs"]), flush=True)
            else:
                print("%-24s %-6s %2d | %7.3f %5s %6s | %7.1f %6.1f | %6.2f %6.2f %6.2f | %6.2f %6.2f | %6.1f %7d %8d" %
                      (name, m, r["height"], r["mops"], x, spread, r["cycles"], r["instr"], r["fill_l2"],
                       r["fill_l3"], r["fill_dram"], r["dtlb"], r["walk"], r["B_leaf"], r["rebuilds"], r["repairs"]), flush=True)
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    with open(out_path, "w") as f:
        w = csv.DictWriter(f, fieldnames=cols, delimiter="\t", extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({k: (round(v, 4) if isinstance(v, float) else v) for k, v in r.items()})


if __name__ == "__main__":
    main()
