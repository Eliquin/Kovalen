#!/usr/bin/env python3
"""licence_check_test.py - tools/rust_licence_check.py's own checks, for
`make rust-check-test` (docs/RUST.md sections 9.4 and 10).

    licence_check_test.py TOOLS_DIR MANIFEST OUT_DIR

1. The SPDX reading: what passes with the permissive list alone, what
   needs a licence the owner accepts crate by crate (MPL-2.0), what is
   refused, and expressions it must not take.
2. The program on MANIFEST (rusthello: one crate, MIT, no dependencies):
   passes and writes its notices; an --accept for a crate it does not
   link that way is refused (an acceptance never outlives its reason); an
   --accept of a licence that is not accepted crate by crate is refused.
"""
import os
import subprocess
import sys


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    tools, manifest, out = sys.argv[1:]
    sys.path.insert(0, tools)
    import rust_licence_check as lc

    failures = []

    def expect(what, got, want):
        if got != want:
            failures.append(f"{what}: got {got!r}, want {want!r}")

    allowed = lc.ALLOWED
    expect("MIT", lc.satisfiable("MIT", allowed), True)
    expect("MIT OR Apache-2.0", lc.satisfiable("MIT OR Apache-2.0", allowed), True)
    expect("old slash form", lc.satisfiable("MIT/Apache-2.0", allowed), True)
    expect("AND needs both", lc.satisfiable("Apache-2.0 AND GPL-2.0", allowed), False)
    expect("a GPL choice", lc.satisfiable("Apache-2.0 OR GPL-2.0-only", allowed), True)
    expect("GPL alone", lc.satisfiable("GPL-3.0", allowed), False)
    expect("WITH", lc.satisfiable("Apache-2.0 WITH LLVM-exception", allowed), True)
    expect("parentheses", lc.satisfiable("(MIT OR Apache-2.0) AND Unicode-3.0", allowed), True)
    expect("MPL alone", lc.satisfiable("MPL-2.0", allowed), False)
    expect("MPL accepted", lc.satisfiable("MPL-2.0", allowed | {"MPL-2.0"}), True)
    for bad in ("MIT OR", "(MIT", "MIT Apache-2.0", "AND MIT"):
        try:
            lc.satisfiable(bad, allowed)
            failures.append(f"{bad!r} was taken")
        except ValueError:
            pass

    script = os.path.join(tools, "rust_licence_check.py")
    os.makedirs(out, exist_ok=True)

    def run(*args):
        return subprocess.run([sys.executable, "-I", script, manifest, "rusthello", *args],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    notices = os.path.join(out, "notices")
    r = run("--list", os.path.join(out, "list.txt"), "--notices", notices)
    if r.returncode != 0 or "1 crates linked" not in r.stdout:
        failures.append(f"rusthello was not passed: {r.stdout}")
    else:
        with open(os.path.join(notices, "crates.txt"), encoding="utf-8") as f:
            text = f.read()
        if "rusthello" not in text or "licence: MIT" not in text:
            failures.append("crates.txt does not name rusthello and its licence")
    r = run("--accept", "rusthello=MPL-2.0")
    if r.returncode == 0 or "does not link under such a licence" not in r.stdout:
        failures.append(f"an --accept with no reason was not refused: {r.stdout}")
    r = run("--accept", "rusthello=GPL-3.0")
    if r.returncode == 0 or "LICENCE one of MPL-2.0" not in r.stdout:
        failures.append(f"an --accept of GPL-3.0 was not refused: {r.stdout}")

    if failures:
        for f in failures:
            print(f"licence_check_test: FAILED {f}")
        sys.exit(1)
    print("licence_check_test: the SPDX reading, a passing program with its notices, "
          "and refused acceptances all as they should be")


if __name__ == "__main__":
    main()
