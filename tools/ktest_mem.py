#!/usr/bin/env python3
"""
ktest_mem.py - which kernel tests keep memory, from a test log made with
"ktest.mem=1" (src/test/ktest.c prints a "mem:" line before the first test
and after each one).

    make test-one KTEST_CMDLINE="ktest.until=notepad_editing ktest.mem=1"
    tools/ktest_mem.py build/test-output.log [how-many]

Prints the memory at the start and at the end, the change of each figure
over the run, and the tests whose own change of free memory was the
largest loss (and what grew meanwhile: the page cache, the block cache,
the kernel heap, /tmp). A loss that is cache is not lost: it is given back
under pressure (mm/page_cache.c, block/block.c); a loss in heap, tmp or
"other" (free memory gone with no figure that grew) is what to look at.
"""
import re
import sys

MEM = re.compile(r"mem: free=(\d+) cache=(\d+) clean=(\d+) blocks=(\d+) heap=(\d+) "
                 r"tmp=(\d+) promised=(\d+) procs=(\d+) names=(\d+)")
TEST = re.compile(r"\[\s*(\d+)/\d+\]\s+(\S+)")
KEYS = ("free", "cache", "clean", "blocks", "heap", "tmp", "promised", "procs", "names")


def main():
    if len(sys.argv) < 2:
        sys.exit("usage: ktest_mem.py LOG [how-many]")
    top = int(sys.argv[2]) if len(sys.argv) > 2 else 25
    rows = []                       # (test name or "", figures)
    name = "(before the first test)"
    with open(sys.argv[1], "rb") as f:
        for raw in f:
            line = raw.decode("utf-8", "replace")
            t = TEST.search(line)
            if t:
                name = t.group(2)
            m = MEM.search(line)
            if m:
                rows.append((name, dict(zip(KEYS, map(int, m.groups())))))
    if len(rows) < 2:
        sys.exit("no mem: lines (was the run booted with ktest.mem=1?)")
    first, last = rows[0][1], rows[-1][1]
    print("%d tests; figures in KiB (procs: programs; names: names in /tmp)" % (len(rows) - 1))
    for k in KEYS:
        print("  %-9s start %9d  end %9d  change %+9d" % (k, first[k], last[k], last[k] - first[k]))
    deltas = []
    for (_, before), (test, after) in zip(rows, rows[1:]):
        d = {k: after[k] - before[k] for k in KEYS}
        grown = d["cache"] + d["blocks"] + d["heap"] + d["tmp"]
        d["other"] = -d["free"] - grown     # free memory gone, no figure grew
        deltas.append((test, d))
    print("\nlargest losses of free memory (KiB):")
    print("  %-55s %8s %8s %8s %8s %8s %8s" % ("test", "free", "cache", "blocks", "heap",
                                             "tmp", "other"))
    for test, d in sorted(deltas, key=lambda x: x[1]["free"])[:top]:
        print("  %-55s %+8d %+8d %+8d %+8d %+8d %+8d" % (test[:55], d["free"], d["cache"],
              d["blocks"], d["heap"], d["tmp"], d["other"]))
    print("\nlargest growth of the kernel heap, /tmp, its names and 'other' (KiB):")
    for key in ("heap", "tmp", "names", "other"):
        worst = sorted(deltas, key=lambda x: -x[1][key])[:8]
        print("  %s: %s" % (key, ", ".join("%s %+d" % (t, d[key]) for t, d in worst
                                           if d[key] > 0) or "none"))


if __name__ == "__main__":
    main()
