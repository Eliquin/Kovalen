#!/bin/sh
# =============================================================================
# rust_check_program.sh PROGRAM LIBC.A [KOVALEN-LIB.A...] - check a Rust program built for
# Kovalen (docs/RUST.md section 3.3) before it goes on an image. Run by
# user/rust/rust.mk after every link; fails loudly, naming what is wrong:
#
#   1. It carries the Kovalen mark (the "Kovalen" ELF note from musl's
#      crt1.o): without it the loader refuses the program anyway, but the
#      build should say so, not the test.
#   2. It has Kovalen's musl in it (the translation layer's
#      __kv_dispatch), not the Linux musl of Rust's own target.
#   3. It is a static executable: no PT_INTERP, no PT_DYNAMIC (Kovalen has
#      no dynamic linker; a static PIE would need a relocating start).
#   4. No segment is both writable and executable (W^X; the loader refuses
#      one too).
#   5. Every function that executes a `syscall` instruction is one of
#      Kovalen's musl (defined in LIBC.A). Rust's standard library makes
#      Linux system calls through musl's syscall() and its wrappers, which
#      the translation layer turns into Kovalen's; a crate that issues a raw
#      Linux system call itself (inline assembly, the `sc` or `syscalls`
#      crates, rustix's linux_raw back end) would reach the kernel with a
#      Linux number and fail in a confusing way, so it is refused here.
#      KOVALEN-LIB.A: Kovalen's own C libraries the program links - the
#      musl bridge, libkovalen-musl.a (windows, drawing, sound; docs/
#      MUSL.md section 3.1), whose functions make KOVALEN's system calls
#      through kovalen.h, as every native program does. Their functions
#      are allowed too (C names: a Rust function's name is mangled, so it
#      can't pass for one of them).
# =============================================================================
set -eu
prog=${1:?usage: rust_check_program.sh PROGRAM LIBC.A [KOVALEN-LIB.A...]}
libc=${2:?usage: rust_check_program.sh PROGRAM LIBC.A [KOVALEN-LIB.A...]}
shift 2
fail() {
    echo "rust_check_program: $prog: $*" >&2
    exit 1
}
[ -f "$prog" ] || fail "no such file"
[ -f "$libc" ] || fail "no C library $libc"
for lib in "$@"; do
    [ -f "$lib" ] || fail "no Kovalen library $lib"
done

readelf -nW "$prog" | grep -q '^ *Kovalen ' ||
    fail "no Kovalen note: it was not linked with Kovalen's crt1.o (tools/kovalen-musl-gcc)"
readelf -hW "$prog" | grep -q 'Type: *EXEC' ||
    fail "not a fixed-address executable (a PIE or a library): build with -C relocation-model=static"
# Kovalen's musl, not the Linux musl Rust's target carries (its
# self-contained libc.a): the translation layer's entry is there.
nm "$prog" 2> /dev/null | grep -q ' __kv_dispatch$' ||
    fail "no __kv_dispatch: not linked with Kovalen's musl (or stripped before the check)"
if readelf -lW "$prog" | grep -Eq '^ *(INTERP|DYNAMIC) '; then
    fail "has PT_INTERP or PT_DYNAMIC: Kovalen runs static programs only (-C target-feature=+crt-static)"
fi
if readelf -lW "$prog" | awk '$1 == "LOAD" && $7 ~ /W/ && $7 ~ /E/ { found = 1 } END { exit !found }'; then
    fail "a LOAD segment is writable and executable (W^X)"
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/rust_check.XXXXXX")
trap 'rm -f "$tmp/libc" "$tmp/callers" "$tmp/foreign"; rmdir "$tmp"' EXIT
nm --defined-only "$libc" "$@" 2> /dev/null | awk 'NF == 3 && $2 ~ /^[TtWi]$/ { print $3 }' |
    sort -u > "$tmp/libc"
[ -s "$tmp/libc" ] || fail "no functions read from $libc"
objdump -d --no-show-raw-insn "$prog" |
    awk '/^[0-9a-f]+ <.*>:$/ { fn = substr($2, 2, length($2) - 3) } $2 == "syscall" { print fn }' |
    sort -u > "$tmp/callers"
comm -23 "$tmp/callers" "$tmp/libc" > "$tmp/foreign"
if [ -s "$tmp/foreign" ]; then
    echo "rust_check_program: $prog: these functions execute a system call themselves, outside Kovalen's musl" >&2
    echo "  (they would reach Kovalen's kernel with a LINUX number; docs/RUST.md section 3.3):" >&2
    sed 's/^/    /' "$tmp/foreign" >&2
    exit 1
fi
