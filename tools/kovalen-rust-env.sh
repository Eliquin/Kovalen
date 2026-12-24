# =============================================================================
# kovalen-rust-env.sh - the shared part of tools/kovalen-rustc and
# tools/kovalen-cargo (docs/RUST.md), sourced by both: it checks that the
# Rust tool chain and its x86_64-unknown-linux-musl standard library are
# installed and that Kovalen's musl is built, and sets
#
#   KV_RUST_TARGET   x86_64-unknown-linux-musl (Rust's own target, unchanged)
#   KV_RUST_LINKER   tools/kovalen-musl-gcc (Kovalen's musl, its crt1.o
#                    with the Kovalen mark, static, W^X, 4 KiB pages)
#   KV_RUST_UNWIND   a folder holding only Rust's libunwind.a
#
# The wrappers then give rustc these flags, the same in both (docs/RUST.md
# section 3 says why each):
#   -C link-self-contained=no  Rust's target ships its own musl (crt1.o,
#                    libc.a): those are LINUX's musl and must not be linked.
#                    "no" makes rustc leave the C library and start files to
#                    the linker, which is Kovalen's musl.
#   -C linker=...    kovalen-musl-gcc: Kovalen's crt1.o (the mark), libc.a.
#   -C relocation-model=static  the target's default with crt-static is a
#                    static PIE; Kovalen loads a program at its link address
#                    (-no-pie in the wrapper), so the code must not need a
#                    relocating start.
#   -C target-feature=+crt-static  a static program (Kovalen has no dynamic
#                    linker); this is the musl target's default, said
#                    explicitly so a user's config cannot turn it off.
#   -C panic=abort   a panic ends the program with SIGABRT's code at once;
#                    no unwinding through musl's frames (docs/RUST.md 4).
#   --cfg=rustix_use_libc  rustix (under std-using crates such as
#                    tempfile, mio's users, terminal crates) issues raw
#                    Linux system calls by default, around musl; this cfg
#                    makes it call libc, i.e. Kovalen's musl. Other crates
#                    with raw system calls are refused after the link
#                    (tools/rust_check_program.sh).
#   --cfg=kovalen    says "Kovalen" to crates that have a Kovalen back end
#                    (Rust's target says Linux): winit and softbuffer with
#                    Kovalen's patches choose Kovalen's windows by it
#                    (docs/RUST.md section 8), and Cargo.toml can use
#                    [target.'cfg(kovalen)'.dependencies].
#   -L native=DIR    the folder with ONLY libunwind.a, which the prebuilt
#                    standard library names (-lunwind) for backtraces.
#                    Taking it from the self-contained folder would put
#                    Rust's crt1.o and libc.a on the search path too.
#
# Nothing is fetched here: rustup installs the tool chain on the PC
# (`rustup target add x86_64-unknown-linux-musl`). KOVALEN_MUSL_SYSROOT
# overrides the sysroot as in kovalen-musl-gcc.
# =============================================================================
kv_rust_fail() {
    echo "$kv_rust_tool: $*" >&2
    exit 1
}

kv_here=$(cd "$(dirname "$0")/.." && pwd)
KV_RUST_TARGET=x86_64-unknown-linux-musl
KV_RUST_LINKER=$kv_here/tools/kovalen-musl-gcc
kv_sysroot=${KOVALEN_MUSL_SYSROOT:-$kv_here/build/musl/sysroot}

[ -f "$kv_sysroot/lib/libc.a" ] && [ -f "$kv_sysroot/lib/kovalen-musl-gcc.specs" ] ||
    kv_rust_fail "Kovalen's musl is not built ($kv_sysroot) - run 'make musl' first"
command -v rustc > /dev/null 2>&1 ||
    kv_rust_fail "rustc is not installed - install Rust with rustup (https://rustup.rs), then 'rustup target add $KV_RUST_TARGET'"
kv_rust_sysroot=$(rustc --print sysroot 2> /dev/null) ||
    kv_rust_fail "'rustc --print sysroot' failed"
kv_rust_lib=$kv_rust_sysroot/lib/rustlib/$KV_RUST_TARGET/lib
ls "$kv_rust_lib"/libstd-*.rlib > /dev/null 2>&1 ||
    kv_rust_fail "Rust's standard library for $KV_RUST_TARGET is not installed - run 'rustup target add $KV_RUST_TARGET'"
kv_unwind_src=$kv_rust_lib/self-contained/libunwind.a
[ -f "$kv_unwind_src" ] ||
    kv_rust_fail "no $kv_unwind_src - the $KV_RUST_TARGET standard library looks incomplete; reinstall it with rustup"

# The tool chain Kovalen's Rust programs were last checked with
# (docs/RUST.md section 2). Another works if its musl target is the same,
# but is not what the tests ran on: said once per build, not refused.
# Shipped Rust programs (Kovalen-apps) pin theirs with a rust-toolchain.toml.
KV_RUST_TESTED=1.97.0
kv_rust_version=$(rustc --version 2> /dev/null | sed -n 's/^rustc \([0-9.]*\).*/\1/p')
if [ "$kv_rust_version" != "$KV_RUST_TESTED" ] && [ -z "${KOVALEN_RUST_QUIET:-}" ]; then
    echo "$kv_rust_tool: note: rustc $kv_rust_version, but Kovalen's Rust tests ran on $KV_RUST_TESTED (docs/RUST.md)" >&2
fi

# One folder per tool chain (its commit hash), so switching tool chains
# never links an old libunwind.a. Copied through a temporary name and
# renamed, so two builds at once never see half a file.
kv_rust_hash=$(rustc -vV | sed -n 's/^commit-hash: //p' | cut -c1-12)
[ -n "$kv_rust_hash" ] || kv_rust_hash=unknown
KV_RUST_UNWIND=${KOVALEN_RUST_BUILD:-$kv_here/build/rust}/unwind-$kv_rust_hash
if ! cmp -s "$kv_unwind_src" "$KV_RUST_UNWIND/libunwind.a"; then
    mkdir -p "$KV_RUST_UNWIND" || kv_rust_fail "cannot make $KV_RUST_UNWIND"
    cp "$kv_unwind_src" "$KV_RUST_UNWIND/libunwind.a.$$" &&
        mv -f "$KV_RUST_UNWIND/libunwind.a.$$" "$KV_RUST_UNWIND/libunwind.a" ||
        kv_rust_fail "cannot copy $kv_unwind_src to $KV_RUST_UNWIND"
fi
