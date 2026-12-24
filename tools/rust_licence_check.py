#!/usr/bin/env python3
# =============================================================================
# rust_licence_check.py - the licence of every crate a Rust program links,
# checked against Kovalen's rules (PLAN.md section 7; docs/RUST.md 9.4).
#
#   tools/rust_licence_check.py MANIFEST PACKAGE [--list FILE]
#                               [--notices DIR] [--accept CRATE=LICENCE]...
#
# Reads `cargo tree` (offline, for x86_64-unknown-linux-musl) of PACKAGE
# in the workspace at MANIFEST: the crates LINKED into the program, normal
# dependencies only. Cargo runs through tools/kovalen-cargo, with the flags
# the build has: `--cfg kovalen` and `--cfg rustix_use_libc` decide which
# target-specific dependencies are in (with plain cargo, winit's X11 and
# Wayland crates would be listed though none is linked). Build dependencies and procedural macros run on the
# PC while building and are not in the program, so they are left out (and
# what only they use).
#
# Each crate's licence (its SPDX expression; "/" is an old way to write
# OR) must be satisfiable with the licences in ALLOWED alone: "MIT OR
# Apache-2.0" passes through MIT, "Apache-2.0 AND ISC" needs both.
# ALLOWED holds PLAN.md section 7's list (MIT, BSD, ISC, zlib, Apache-2.0)
# and other permissive licences with no copyleft and no field-of-use
# limits, each with why it is here. A crate whose licence can only be met
# with one of OWNER_PENDING (file-level copyleft: MPL-2.0) fails the build
# unless the owner accepted that crate: `--accept CRATE=LICENCE`, written
# in the app's make file with the PLAN.md row that records the decision
# (Kovalen-apps' wordcraft: option-ext=MPL-2.0, K620). Anything else - GPL,
# LGPL, AGPL, SSPL, an unknown or missing licence - fails the build.
#
# --list FILE writes every linked crate, version, source and licence
# (the record docs/RUST.md points to; under build/, never committed).
#
# --notices DIR writes DIR/crates.txt, the notices a package carries for
# the crates it links (docs/RUST.md section 10): every crate with its
# version, source, licence and authors, and the licence files of its
# source (LICENSE*, LICENCE*, COPYING*, NOTICE*, COPYRIGHT*, UNLICENSE and
# Cargo.toml's license-file), each text written once and named by number
# from every crate that has it. A crate whose source holds none (some
# crates.io crates) is listed with its licence and authors, and counted in
# the summary line: never left out without a word. A workspace or git
# crate without files of its own takes those of the folders above it, up
# to the workspace's or the git checkout's top.
# =============================================================================
import hashlib
import json
import os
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
# Licences the owner accepts crate by crate (--accept CRATE=LICENCE):
# without that, a crate that needs one fails the build.
OWNER_PENDING = {
    "MPL-2.0",              # file-level copyleft: unchanged files are fine
                            # to link, their source stays available; the
                            # owner decides per crate (option-ext: K620)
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


# cargo with the build's flags (kovalen-cargo, next to this file).
CARGO = os.path.join(os.path.dirname(os.path.abspath(__file__)), "kovalen-cargo")

LICENCE_FILE = re.compile(r"^(LICEN[CS]E|COPYING|NOTICE|COPYRIGHT|UNLICENSE)([-._].*)?$", re.I)
NOTICE_FILE_MAX = 1 << 20           # a licence file bigger than this is not one


def licence_files(folder):
    try:
        names = sorted(os.listdir(folder))
    except OSError:
        return []
    return [os.path.join(folder, n) for n in names
            if LICENCE_FILE.match(n) and os.path.isfile(os.path.join(folder, n))]


def crate_notices(pkg, top):
    """The licence files of the crate `pkg` (cargo metadata's package):
    its own folder's, or for a workspace or git crate the nearest folder
    above with any, never above `top` (None: the crate's folder only)."""
    folder = os.path.dirname(pkg["manifest_path"])
    files = licence_files(folder)
    extra = pkg.get("license_file")
    if extra:
        path = os.path.normpath(os.path.join(folder, extra))
        if os.path.isfile(path) and path not in files:
            files.append(path)
    while not files and top and folder != top and folder.startswith(top + os.sep):
        folder = os.path.dirname(folder)
        files = licence_files(folder)
    return files


def git_top(manifest_path):
    """A git crate's checkout folder (CARGO_HOME/git/checkouts/NAME/REV)."""
    parts = manifest_path.split(os.sep)
    for i in range(len(parts) - 3):
        if parts[i] == "git" and parts[i + 1] == "checkouts":
            return os.sep.join(parts[:i + 4])
    return None


def write_notices(out_dir, manifest, package, crates):
    """DIR/crates.txt for the linked crates (see the top)."""
    meta = subprocess.run(
        [CARGO, "metadata", "--format-version", "1", "--locked", "--offline",
         "--manifest-path", manifest, "--filter-platform", "x86_64-unknown-linux-musl"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if meta.returncode != 0:
        sys.stderr.write(meta.stderr)
        sys.exit(f"rust_licence_check: cargo metadata failed ({meta.returncode})")
    data = json.loads(meta.stdout)
    workspace = os.path.normpath(data["workspace_root"])
    by_key = {}
    for pkg in data["packages"]:
        by_key.setdefault((pkg["name"], pkg["version"]), []).append(pkg)
    texts, order, entries, bare = {}, [], [], []
    for (name, version), (lic, where) in sorted(crates.items()):
        # cargo tree writes "v1.2.3", cargo metadata "1.2.3".
        candidates = by_key.get((name, version[1:] if version.startswith("v") else version), [])
        if len(candidates) > 1:
            # The same name and version from two sources (a fork): the
            # one cargo tree named.
            want = where.split("#")[0]
            picked = [p for p in candidates if want and want in (p.get("source") or "")]
            if where == "crates.io":
                picked = [p for p in candidates if (p.get("source") or "").startswith("registry+")]
            candidates = picked or candidates
        if not candidates:
            sys.exit(f"rust_licence_check: cargo metadata does not know {name} {version}")
        pkg = candidates[0]
        source = pkg.get("source") or ""
        top = (git_top(pkg["manifest_path"]) if source.startswith("git+") else
               workspace if not source else None)
        ids = []
        for path in crate_notices(pkg, top):
            with open(path, "rb") as f:
                body = f.read(NOTICE_FILE_MAX + 1)
            if len(body) > NOTICE_FILE_MAX:
                sys.exit(f"rust_licence_check: {path} is over {NOTICE_FILE_MAX} bytes")
            digest = hashlib.sha256(body).hexdigest()
            if digest not in texts:
                texts[digest] = (len(order) + 1, os.path.basename(path), body)
                order.append(digest)
            ids.append(texts[digest][0])
        if not ids:
            bare.append(f"{name} {version}")
        authors = ", ".join(pkg.get("authors") or []) or "(no authors given)"
        entries.append(f"{name} {version} ({where})\n    licence: {lic or '(none)'}\n"
                       f"    authors: {authors}\n    texts: "
                       f"{', '.join('#' + str(i) for i in ids) if ids else 'none in its source; the licence above applies'}\n")
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, "crates.txt")
    line = "-" * 72
    with open(out + ".new", "w", encoding="utf-8", errors="replace") as f:
        f.write(f"The Rust crates linked into {package} ({len(entries)}), with their licences\n")
        f.write("(made by Kovalen's tools/rust_licence_check.py from cargo tree and cargo metadata)\n\n")
        f.write("".join(entries))
        for digest in order:
            number, base, body = texts[digest]
            f.write(f"\n{line}\n#{number} ({base})\n{line}\n")
            f.write(body.decode("utf-8", errors="replace"))
    os.replace(out + ".new", out)
    return len(order), bare


def main():
    args = sys.argv[1:]
    list_file = notices_dir = None
    accepted = {}

    def option(flag):
        i = args.index(flag)
        if i + 1 >= len(args):
            sys.exit(f"rust_licence_check: {flag} needs a value")
        value = args[i + 1]
        del args[i:i + 2]
        return value

    while "--list" in args or "--notices" in args or "--accept" in args:
        if "--list" in args:
            list_file = option("--list")
        if "--notices" in args:
            notices_dir = option("--notices")
        if "--accept" in args:
            crate, sep, lic = option("--accept").partition("=")
            if not sep or not crate or lic not in OWNER_PENDING:
                sys.exit("rust_licence_check: --accept takes CRATE=LICENCE, LICENCE one of "
                         + ", ".join(sorted(OWNER_PENDING)))
            accepted.setdefault(crate, set()).add(lic)
    if len(args) != 2:
        sys.exit("usage: rust_licence_check.py MANIFEST PACKAGE [--list FILE] [--notices DIR] "
                 "[--accept CRATE=LICENCE]...")
    manifest, package = args
    # cargo tree, not cargo metadata: metadata resolves the features of
    # the whole workspace together, so it names crates other members ask
    # for; the tree is what building PACKAGE alone links. "normal" edges
    # without procedural macros: what is in the program.
    tree = subprocess.run(
        [CARGO, "tree", "--locked", "--offline", "--manifest-path", manifest,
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
            if lic and satisfiable(lic, ALLOWED | accepted.get(name, set())):
                pending.append(f"{name} {version} ({lic})")
                continue
            if lic and satisfiable(lic, ALLOWED | OWNER_PENDING):
                bad.append(f"{name} {version}: {lic}, which the owner has not accepted for "
                           f"this program (--accept {name}=LICENCE once they have)")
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
        print(f"rust_licence_check: {package}: {line}: accepted by the owner (--accept)",
              file=sys.stderr)
    if bad:
        for line in bad:
            print(f"rust_licence_check: {package} links {line}: refused (PLAN.md section 7)",
                  file=sys.stderr)
        sys.exit(1)
    unused = sorted(set(accepted) - {p.split(" ")[0] for p in pending})
    if unused:
        sys.exit(f"rust_licence_check: --accept names {', '.join(unused)}, which {package} "
                 "does not link under such a licence: take it out")
    note = ""
    if notices_dir:
        count, bare = write_notices(notices_dir, manifest, package, crates)
        note = f"; {count} licence texts in {notices_dir}/crates.txt"
        if bare:
            note += f" ({len(bare)} crates have no licence file in their source: listed there)"
    print(f"rust_licence_check: {package}: {len(rows)} crates linked, every licence "
          f"permissive{' (' + str(len(pending)) + ' accepted by the owner)' if pending else ''}{note}")


if __name__ == "__main__":
    main()
