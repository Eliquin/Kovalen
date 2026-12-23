#!/bin/sh
# =============================================================================
# rust_notices.sh OUT - the licence notices a Rust program for Kovalen
# carries wherever it is shipped (docs/RUST.md section 6). Such a program
# holds three other people's works, whose licences ask that the notice go
# with every copy:
#
#   rust-std.txt    Rust's standard library (and the crates it is built
#                   from: hashbrown, compiler_builtins, ...): Apache-2.0 OR
#                   MIT; Rust's own COPYRIGHT-library (every crate and file
#                   with its licence and notices), then the two licence
#                   texts. One file under Unicode-3.0 (core's Unicode
#                   tables): its text too.
#   libunwind.txt   LLVM's libunwind (libunwind.a of Rust's musl target,
#                   built from src/llvm-project/libunwind): Apache-2.0 WITH
#                   LLVM-exception AND NCSA, as Rust's COPYRIGHT says for
#                   src/llvm-project
#   musl.txt        Kovalen's musl: musl's COPYRIGHT (MIT)
#
# The texts are the tool chain's own files - never typed in here: rustup
# installs them in $(rustc --print sysroot)/share/doc/rust, and musl's
# comes from its SHA-256-checked tarball (tools/fetch_musl.sh). Nothing in
# them is GPL: the GPL texts in that folder are the compiler's (GCC's
# runtime parts of rustc's own build), which no Kovalen program links.
#
# The Rust programs of this repository are on the test images only, so no
# stick carries these today; an app with a Rust program (Kovalen-apps)
# puts OUT in its package as licenses/, as kui-lua's notices are.
# =============================================================================
set -eu
[ $# -eq 1 ] || { echo "usage: $0 OUT" >&2; exit 2; }
OUT=$1
here=$(cd "$(dirname "$0")/.." && pwd)
EXTERNAL_DIR=${EXTERNAL_DIR:-$here/external}
fail() { echo "rust_notices: $*" >&2; exit 1; }

command -v rustc > /dev/null 2>&1 || fail "rustc is not installed (rustup)"
docs=$(rustc --print sysroot)/share/doc/rust
version=$(rustc --version)
for f in COPYRIGHT-library.html licenses/Apache-2.0.txt licenses/MIT.txt licenses/Unicode-3.0.txt \
         licenses/LLVM-exception.txt licenses/NCSA.txt; do
    [ -s "$docs/$f" ] || fail "$docs/$f is missing (the rust-docs part of the tool chain: rustup component add rust-docs)"
done
musl_version=$(sed -n 's/^VERSION="\([^"]*\)".*/\1/p' "$here/tools/fetch_musl.sh" | head -n 1)
musl_tar=$EXTERNAL_DIR/musl-$musl_version.tar.gz
[ -s "$musl_tar" ] || fail "$musl_tar is missing (tools/fetch_musl.sh fetches it)"

mkdir -p "$OUT"
line="----------------------------------------------------------------------"
# COPYRIGHT-library is HTML: its text, tags taken out, entities read.
html_text() {
    sed -e 's/<[^>]*>//g' -e 's/&lt;/</g' -e 's/&gt;/>/g' -e 's/&quot;/"/g' \
        -e "s/&#39;/'/g" -e 's/&amp;/\&/g' "$1" | cat -s
}
{
    printf "Rust's standard library (%s) - Apache-2.0 OR MIT\n" "$version"
    printf 'From the tool chain rustup installed: %s\n%s\n' "$docs/COPYRIGHT-library.html" "$line"
    html_text "$docs/COPYRIGHT-library.html"
    printf '\n%s\nApache-2.0\n%s\n' "$line" "$line"
    cat "$docs/licenses/Apache-2.0.txt"
    printf '\n%s\nMIT\n%s\n' "$line" "$line"
    cat "$docs/licenses/MIT.txt"
    printf '\n%s\nUnicode-3.0\n%s\n' "$line" "$line"
    cat "$docs/licenses/Unicode-3.0.txt"
} > "$OUT/rust-std.txt.new"
{
    printf "LLVM's libunwind (in Rust's x86_64-unknown-linux-musl target, %s)\n" "$version"
    printf 'Apache-2.0 WITH LLVM-exception AND NCSA (Rust COPYRIGHT: src/llvm-project)\n%s\n' "$line"
    cat "$docs/licenses/Apache-2.0.txt"
    printf '\n%s\nLLVM-exception\n%s\n' "$line" "$line"
    cat "$docs/licenses/LLVM-exception.txt"
    printf '\n%s\nNCSA\n%s\n' "$line" "$line"
    cat "$docs/licenses/NCSA.txt"
} > "$OUT/libunwind.txt.new"
{
    printf 'musl %s - MIT\nFrom %s (COPYRIGHT)\n%s\n' "$musl_version" "$musl_tar" "$line"
    tar -xzOf "$musl_tar" "musl-$musl_version/COPYRIGHT"
} > "$OUT/musl.txt.new"
for f in rust-std libunwind musl; do
    [ -s "$OUT/$f.txt.new" ] || fail "$OUT/$f.txt came out empty"
    mv -f "$OUT/$f.txt.new" "$OUT/$f.txt"
done
