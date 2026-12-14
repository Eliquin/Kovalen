#!/usr/bin/env python3
"""bench_compare.py - compare two sets of kernel benchmark results.

    tools/bench_compare.py build/bench/OLD build/bench/NEW    (folders: every boot)
    tools/bench_compare.py OLD.txt NEW.txt
    tools/bench_compare.py --old a1.txt a2.txt --new b1.txt b2.txt
    tools/bench_compare.py --fail-on-worse OLD.txt NEW.txt   (exit 1 if worse)

The files are what tests/run-bench.sh writes (build/bench/NAME/boot-N.txt,
a folder standing for all its boots): one
KBENCH line per result (src/test/kbench.h). For each result found in both
sets this prints the old and new value, the change, and a verdict:

  better / worse   the change is larger than the noise of either side
  same             the change is within the noise
  (no verdict)     a plain value (kbench_value): only the change is shown

A time is judged on its fastest sample, a throughput on its best round
(see measures()). A change is "better" or "worse" only when every boot of
one side beats every boot of the other AND the medians differ by more
than --floor (default 5 %); otherwise "same". The line shows each side's
range. Run the two sides' boots alternately (tools/bench_ab.sh), so a
host that slows down or speeds up meanwhile weighs on both alike. A latency
result is compared on p50 and on p99 (the worst cases are what latency
benchmarks are for); its max is shown, not judged (one stray interrupt).

THE NOISE FLOOR. Within one boot a measurement looks steadier than it
is: between boots of the same kernel, results move by 10-25 % on a busy
host under QEMU without KVM (measured, December 2026). So a verdict needs
several boots per side (run-bench.sh makes 3), and --floor should be at
least what an A/A comparison - the same kernel against itself, boots
alternated - shows:
`--aa OLD NEW` prints, for two runs of the SAME code, the change per
result and the floor that would have called every one of them "same".

Numbers measured on different machines are not comparable: if the
headers differ (QEMU or real hardware, acceleration, processors, RAM),
this says so first.
"""
import argparse
import glob
import os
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
    """The judged numbers of one result: [(label, value, lower_is_better)].

    A time is judged on its MINIMUM sample and a throughput on its
    MAXIMUM round: whatever else the host or the kernel does meanwhile
    only ever adds time, so the best sample is the closest to what the
    code costs. Measured (December 2026, QEMU without KVM): between two
    boots of the same kernel the median moved up to 54 %, the minimum
    mostly within 6 %. The median is still printed in the result files.
    """
    if unit == "ns_per_op":
        v = number(fields, "min")
        return [("", v, True)] if v is not None and v > 0 else []
    if unit == "ops_per_s":
        v = number(fields, "max")
        return [("", v, False)] if v is not None and v > 0 else []
    if unit == "ns":
        out = []
        for key in ("p50", "p99"):
            v = number(fields, key)
            if v is not None and v > 0:
                out.append((" " + key, v, True))
        return out
    v = number(fields, "value")
    return [("", v, None)] if v is not None else []


def combine(sets, name):
    """One result across the boots of one side: [(label, values, lower_is_better)]."""
    per_run = [measures(*s[name]) for s in sets if name in s]
    if not per_run or not per_run[0]:
        return []
    out = []
    for i, (label, _, lower) in enumerate(per_run[0]):
        out.append((label, [r[i][1] for r in per_run if len(r) > i], lower))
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
    ap.add_argument("--floor", type=float, default=5.0,
                    help="smallest noise in percent (default 5)")
    ap.add_argument("--fail-on-worse", action="store_true")
    ap.add_argument("--aa", action="store_true",
                    help="the two sides ran the same code: report the noise floor")
    args = ap.parse_args()

    old_paths, new_paths = args.old, args.new
    if args.files:
        if old_paths or new_paths or len(args.files) != 2:
            ap.error("give OLD.txt NEW.txt, or --old ... --new ...")
        old_paths, new_paths = [args.files[0]], [args.files[1]]
    if not old_paths or not new_paths:
        ap.error("give OLD.txt NEW.txt, or --old ... --new ...")

    def expand(paths):
        out = []
        for p in paths:
            if os.path.isdir(p):
                boots = sorted(glob.glob(os.path.join(p, "boot-*.txt")))
                if not boots:
                    sys.exit(f"bench_compare: no boot-*.txt in {p}")
                out.extend(boots)
            else:
                out.append(p)
        return out
    old = [read_file(p) for p in expand(old_paths)]
    new = [read_file(p) for p in expand(new_paths)]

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

    if min(len(old), len(new)) < 5:
        print("WARNING: fewer than 5 boots on a side: a verdict needs every boot of one "
              "side to beat every boot of the other, which chance alone does too "
              "often with fewer\n")
    old_sets = [r[0] for r in old]
    new_sets = [r[0] for r in new]
    names = sorted(set().union(*old_sets) | set().union(*new_sets))
    floor = args.floor / 100
    counts = {"better": 0, "worse": 0, "same": 0}
    width = max(len(n) for n in names) + 5
    worst_aa, worst_aa_name = 0.0, "-"
    print(f"{'result':<{width}} {'old':>10} {'new':>10} {'change':>8}  verdict (noise)")
    for name in names:
        in_old = any(name in s for s in old_sets)
        in_new = any(name in s for s in new_sets)
        if not (in_old and in_new):
            print(f"{name:<{width}} {'only in ' + ('old' if in_old else 'new'):>21}")
            continue
        unit = next(s[name][0] for s in old_sets if name in s)
        for (label, ovals, lower), (_, nvals, _) in zip(combine(old_sets, name),
                                                       combine(new_sets, name)):
            ov, nv = statistics.median(ovals), statistics.median(nvals)
            change = (nv - ov) / ov if ov else 0.0
            line = f"{name + label:<{width}} {fmt(ov):>10} {fmt(nv):>10} {change * 100:+7.1f}%"
            if lower is None:
                print(line + f"  ({unit})")
                continue
            if abs(change) > worst_aa:
                worst_aa, worst_aa_name = abs(change), name + label
            # Better or worse only if every boot of one side beats every
            # boot of the other (with 5 boots a side, chance alone does
            # that less than 1 % of the time) AND by more than the floor.
            separated = max(nvals) < min(ovals) or min(nvals) > max(ovals)
            if abs(change) <= floor or not separated:
                verdict = "same"
            elif (change < 0) == lower:
                verdict = "better"
            else:
                verdict = "worse"
            counts[verdict] += 1
            span = f"{fmt(min(ovals))}-{fmt(max(ovals))} vs {fmt(min(nvals))}-{fmt(max(nvals))}"
            print(line + f"  {verdict} ({span}) {unit}")
    print()
    print(f"{counts['better']} better, {counts['worse']} worse, {counts['same']} the same "
          f"within the noise")
    if args.aa:
        print(f"\nA/A: the largest change between two runs of the same code was "
              f"{worst_aa * 100:.1f}% ({worst_aa_name}); a --floor of at least "
              f"{worst_aa * 100 + 1:.0f} would have called every result the same")
    return 1 if args.fail_on_worse and counts["worse"] else 0


if __name__ == "__main__":
    sys.exit(main())
