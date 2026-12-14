#!/usr/bin/env python3
"""bench_compare.py - compare two sets of kernel benchmark results.

    tools/bench_compare.py OLD.txt NEW.txt
    tools/bench_compare.py --old a1.txt a2.txt --new b1.txt b2.txt
    tools/bench_compare.py --fail-on-worse OLD.txt NEW.txt   (exit 1 if worse)

The files are what tests/run-bench.sh writes (build/bench/NAME.txt): one
KBENCH line per result (src/test/kbench.h). For each result found in both
sets this prints the old and new value, the change, and a verdict:

  better / worse   the change is larger than the noise of either side
  same             the change is within the noise
  (no verdict)     a plain value (kbench_value): only the change is shown

The noise of a timing is its own spread: half of p90 - p10 relative to
the median (ns_per_op), half of max - min of the rounds (ops_per_s), never
less than --floor (default 3 %). Several files on one side (repeated runs)
are combined: the median of their medians, the largest spread. A latency
result is compared on p50 and on p99 (the worst cases are what latency
benchmarks are for); its max is shown, not judged (one stray interrupt).

Numbers measured on different machines are not comparable: if the
headers differ (QEMU or real hardware, acceleration, processors, RAM),
this says so first.
"""
import argparse
import statistics
import sys

HEADER_KEYS_HOST = ("machine", "accel", "smp", "mem", "host_cpu")
HEADER_KEYS_KERNEL = ("cpus", "ram_mib", "clock_resolution_ns")


def parse_fields(words):
    fields = {}
    for w in words:
        if "=" in w:
            k, v = w.split("=", 1)
            fields[k] = v
    return fields


def read_file(path):
    """Results {name: (kind, fields)}, and the two header lines' fields."""
    results, host, kernel = {}, {}, {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            words = line.split()
            if not words:
                continue
            if words[0] == "HOST-HEADER":
                host = parse_fields(words[1:])
            elif words[0] == "KBENCH-HEADER":
                kernel = parse_fields(words[1:])
            elif words[0] == "KBENCH" and len(words) >= 3:
                name, unit = words[1], words[2]
                results[name] = (unit, parse_fields(words[3:]))
    if not results:
        sys.exit(f"bench_compare: no KBENCH results in {path}")
    return results, host, kernel


def number(fields, key):
    try:
        return float(fields[key])
    except (KeyError, ValueError):
        return None


def measures(unit, fields):
    """The judged numbers of one result: [(label, value, spread, lower_is_better)]."""
    if unit == "ns_per_op":
        med, p10, p90 = (number(fields, k) for k in ("median", "p10", "p90"))
        if med is None or med <= 0:
            return []
        spread = (p90 - p10) / 2 / med if p10 is not None and p90 is not None else 0.0
        return [("", med, spread, True)]
    if unit == "ops_per_s":
        med, lo, hi = (number(fields, k) for k in ("median", "min", "max"))
        if med is None or med <= 0:
            return []
        spread = (hi - lo) / 2 / med if lo is not None and hi is not None else 0.0
        return [("", med, spread, False)]
    if unit == "ns":
        out = []
        for key in ("p50", "p99"):
            v = number(fields, key)
            if v is not None and v > 0:
                out.append((" " + key, v, 0.0, True))
        return out
    v = number(fields, "value")
    return [("", v, None, None)] if v is not None else []


def combine(sets, name):
    """Combine one result across repeated runs: median value, largest spread."""
    per_run = [measures(*s[name]) for s in sets if name in s]
    if not per_run or not per_run[0]:
        return []
    out = []
    for i, (label, _, _, lower) in enumerate(per_run[0]):
        values = [r[i][1] for r in per_run if len(r) > i]
        spreads = [r[i][2] for r in per_run if len(r) > i and r[i][2] is not None]
        # Run-to-run differences are noise too.
        if len(values) > 1:
            med = statistics.median(values)
            spreads.append((max(values) - min(values)) / 2 / med if med else 0.0)
        out.append((label, statistics.median(values), max(spreads) if spreads else None, lower))
    return out


def fmt(v):
    if v >= 1e6:
        return f"{v / 1e6:.2f}M"
    if v >= 1e4:
        return f"{v / 1e3:.1f}k"
    return f"{v:.1f}"


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("files", nargs="*", help="OLD.txt NEW.txt")
    ap.add_argument("--old", nargs="+", default=[])
    ap.add_argument("--new", nargs="+", default=[])
    ap.add_argument("--floor", type=float, default=3.0,
                    help="smallest noise in percent (default 3)")
    ap.add_argument("--fail-on-worse", action="store_true")
    args = ap.parse_args()

    old_paths, new_paths = args.old, args.new
    if args.files:
        if old_paths or new_paths or len(args.files) != 2:
            ap.error("give OLD.txt NEW.txt, or --old ... --new ...")
        old_paths, new_paths = [args.files[0]], [args.files[1]]
    if not old_paths or not new_paths:
        ap.error("give OLD.txt NEW.txt, or --old ... --new ...")

    old = [read_file(p) for p in old_paths]
    new = [read_file(p) for p in new_paths]

    # Comparable machines?
    def header_of(run):
        _, host, kernel = run
        return tuple(host.get(k, "?") for k in HEADER_KEYS_HOST) + \
            tuple(kernel.get(k, "?") for k in HEADER_KEYS_KERNEL)
    headers = {header_of(r) for r in old + new}
    if len(headers) > 1:
        print("WARNING: the runs were measured on different machines; the numbers "
              "below are not comparable:")
        for h in sorted(headers):
            print("   ", " ".join(f"{k}={v}" for k, v in
                              zip(HEADER_KEYS_HOST + HEADER_KEYS_KERNEL, h)))
        print()
    for label, runs in (("old", old), ("new", new)):
        commits = sorted({r[2].get("commit", "?") for r in runs})
        print(f"{label}: {', '.join(commits)} ({len(runs)} run{'s' if len(runs) > 1 else ''})")
    print()

    old_sets = [r[0] for r in old]
    new_sets = [r[0] for r in new]
    names = sorted(set().union(*old_sets) | set().union(*new_sets))
    floor = args.floor / 100
    counts = {"better": 0, "worse": 0, "same": 0}
    width = max(len(n) for n in names) + 5
    print(f"{'result':<{width}} {'old':>10} {'new':>10} {'change':>8}  verdict (noise)")
    for name in names:
        in_old = any(name in s for s in old_sets)
        in_new = any(name in s for s in new_sets)
        if not (in_old and in_new):
            print(f"{name:<{width}} {'only in ' + ('old' if in_old else 'new'):>21}")
            continue
        unit = next(s[name][0] for s in old_sets if name in s)
        for (label, ov, osp, lower), (_, nv, nsp, _) in zip(combine(old_sets, name),
                                                             combine(new_sets, name)):
            change = (nv - ov) / ov if ov else 0.0
            line = f"{name + label:<{width}} {fmt(ov):>10} {fmt(nv):>10} {change * 100:+7.1f}%"
            if lower is None:
                print(line + f"  ({unit})")
                continue
            noise = max(floor, osp or 0.0, nsp or 0.0)
            if abs(change) <= noise:
                verdict = "same"
            elif (change < 0) == lower:
                verdict = "better"
            else:
                verdict = "worse"
            counts[verdict] += 1
            print(line + f"  {verdict} (±{noise * 100:.1f}%) {unit}")
    print()
    print(f"{counts['better']} better, {counts['worse']} worse, {counts['same']} the same "
          f"within the noise")
    return 1 if args.fail_on_worse and counts["worse"] else 0


if __name__ == "__main__":
    sys.exit(main())
