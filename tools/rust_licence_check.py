#!/usr/bin/env python3
# =============================================================================
# rust_licence_check.py - the licence of every crate a Rust program links,
# checked against Kovalen's rules (PLAN.md section 7; docs/RUST.md 8.4).
#
#   tools/rust_licence_check.py MANIFEST PACKAGE [--list FILE]
#
# Reads `cargo tree` (offline, for x86_64-unknown-linux-musl) of PACKAGE
# in the workspace at MANIFEST: the crates LINKED into the program, normal
# dependencies only. Build dependencies and procedural macros run on the
# PC while building and are not in the program, so they are left out (and
# what only they use).
#
# Each crate's licence (its SPDX expression; "/" is an old way to write
# OR) must be satisfiable with the licences in ALLOWED alone: "MIT OR
# Apache-2.0" passes through MIT, "Apache-2.0 AND ISC" needs both.
# ALLOWED holds PLAN.md section 7's list (MIT, BSD, ISC, zlib, Apache-2.0)
# and other permissive licences with no copyleft and no field-of-use
# limits, each with why it is here. A crate whose licence can only be met
# with one of OWNER_PENDING is reported and allowed only on the test
# images (no stick carries wordcraft-cli): the owner decides before any
# shipping program links it. Anything else - GPL, LGPL, AGPL, SSPL, an
# unknown or missing licence - fails the build.
#
# --list FILE writes every linked crate, version, source and licence
# (the record docs/RUST.md points to; under build/, never committed).
# =============================================================================
import re
import subprocess
import sys

ALLOWED = {
    # PLAN.md section 7's list.
    "MIT", "Apache-2.0", "BSD-2-Clause", "BSD-3-Clause", "ISC", "Zlib",
    "Apache-2.0 WITH LLVM-exception",   # Apache-2.0 with a wider grant
    # Public-domain-like, no conditions at all.
    "0BSD", "MIT-0", "Unlicense", "CC0-1.0",
    # Permissive like MIT, with only a notice to keep.
    "BSL-1.0",              # Boost: no notice needed even in binaries
    "Unicode-3.0",          # Unicode's data files (ICU, unicode-ident);
                            # already in Rust's own std (docs/RUST.md 6)
    "IJG",                  # the Independent JPEG Group's (jpeg-encoder)
    "CDLA-Permissive-2.0",  # a data licence (webpki-roots' list of CAs)
}
# Licences the owner has to accept before a SHIPPING program links them.
OWNER_PENDING = {
    "MPL-2.0",              # file-level copyleft: unchanged files are
                            # fine to link, but the owner decides (K620)
}


def tokens(expr):
    return re.findall(r"\(|\)|[A-Za-z0-9.+-]+(?: WITH [A-Za-z0-9.+-]+)?", expr)


def satisfiable(expr, allowed):
    """Can the SPDX expression be met using only `allowed` licences?"""
    toks = tokens(expr.replace("/", " OR "))
    pos = 0

    def parse_or():
        nonlocal pos
        value = parse_and()
        while pos < len(toks) and toks[pos] == "OR":
            pos += 1
            right = parse_and()
            value = value or right
        return value

    def parse_and():
        nonlocal pos
        value = parse_atom()
        while pos < len(toks) and toks[pos] == "AND":
            pos += 1
            right = parse_atom()
            value = value and right
        return value

    def parse_atom():
        nonlocal pos
        if pos >= len(toks):
            raise ValueError("expression ends early")
        tok = toks[pos]
        pos += 1
        if tok == "(":
            value = parse_or()
            if pos >= len(toks) or toks[pos] != ")":
                raise ValueError("unbalanced parenthesis")
            pos += 1
            return value
        if tok in ("AND", "OR", ")"):
            raise ValueError(f"unexpected {tok}")
        return tok in allowed

    value = parse_or()
    if pos != len(toks):
        raise ValueError("trailing words")
    return value


def main():
    args = sys.argv[1:]
    list_file = None
    if "--list" in args:
        i = args.index("--list")
        if i + 1 >= len(args):
            sys.exit("rust_licence_check: --list needs a file")
        list_file = args[i + 1]
        del args[i:i + 2]
    if len(args) != 2:
        sys.exit("usage: rust_licence_check.py MANIFEST PACKAGE [--list FILE]")
    manifest, package = args
    # cargo tree, not cargo metadata: metadata resolves the features of
    # the whole workspace together, so it names crates other members ask
    # for; the tree is what building PACKAGE alone links. "normal" edges
    # without procedural macros: what is in the program.
    tree = subprocess.run(
        ["cargo", "tree", "--locked", "--offline", "--manifest-path", manifest,
         "-p", package, "--target", "x86_64-unknown-linux-musl",
         "-e", "normal,no-proc-macro", "--prefix", "none", "--no-dedupe",
         "--format", "{p}\t{l}"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    # cargo's warnings (patches the workspace does not use here) are
    # shown only when it fails.
    if tree.returncode != 0:
        sys.stderr.write(tree.stderr)
        sys.exit(f"rust_licence_check: cargo tree failed ({tree.returncode})")
    out = tree.stdout
    crates = {}
    for line in out.splitlines():
        if "\t" not in line:
            continue
        what, lic = line.split("\t", 1)
        parts = what.split(" ", 2)
        if len(parts) < 2:
            sys.exit(f"rust_licence_check: cannot read cargo tree's line {line!r}")
        name, version = parts[0], parts[1]
        source = parts[2].strip("()") if len(parts) > 2 else "crates.io"
        where = ("workspace" if source.startswith("/") else
                 source.split("?")[0] if source.startswith("http") else source)
        crates[(name, version)] = (lic.strip(), where)
    if not crates:
        sys.exit(f"rust_licence_check: cargo tree names no crates for {package!r}")

    bad, pending, rows = [], [], []
    for (name, version), (lic, where) in sorted(crates.items()):
        rows.append(f"{name} {version} | {lic or '(none)'} | {where}")
        try:
            if lic and satisfiable(lic, ALLOWED):
                continue
            if lic and satisfiable(lic, ALLOWED | OWNER_PENDING):
                pending.append(f"{name} {version} ({lic})")
                continue
        except ValueError as e:
            bad.append(f"{name} {version}: licence {lic!r} not understood ({e})")
            continue
        bad.append(f"{name} {version}: {lic or 'no licence given'}")

    if list_file:
        with open(list_file, "w", encoding="utf-8") as f:
            f.write(f"# The crates {package} links ({len(rows)}), from cargo tree\n")
            f.write("\n".join(rows) + "\n")
    for line in pending:
        print(f"rust_licence_check: {package}: {line}: for the owner to accept before "
              "anything that ships links it (test images only)", file=sys.stderr)
    if bad:
        for line in bad:
            print(f"rust_licence_check: {package} links {line}: refused (PLAN.md section 7)",
                  file=sys.stderr)
        sys.exit(1)
    print(f"rust_licence_check: {package}: {len(rows)} crates linked, every licence "
          f"permissive{' (' + str(len(pending)) + ' waiting for the owner)' if pending else ''}")


if __name__ == "__main__":
    main()
