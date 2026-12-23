#!/bin/sh
# =============================================================================
# rust_check_program.sh PROGRAM LIBC.A - check a Rust program built for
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
#      The same for `sysenter` and `int $0x80` (both a #GP on Kovalen:
#      the program ends with SIGSEGV).
#
# Check 5 is a LINT, not a proof: it reads the disassembly for the three
# instructions, attributes each to the function symbol it lies in, and
# trusts the symbol names. Code that builds a system call at run time, or
# hides one in data, is not seen; what stops such a program is the kernel,
# where every call is checked as any other (docs/RUST.md section 3.3).
# =============================================================================
set -eu
prog=${1:?usage: rust_check_program.sh PROGRAM LIBC.A}
libc=${2:?usage: rust_check_program.sh PROGRAM LIBC.A}
fail() {
    echo "rust_check_program: $prog: $*" >&2
    exit 1
}
[ -f "$prog" ] || fail "no such file"
[ -f "$libc" ] || fail "no C library $libc"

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

command -v objdump > /dev/null 2>&1 || fail "objdump (binutils) is needed for the system call check"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/rust_check.XXXXXX")
trap 'rm -f "$tmp/libc" "$tmp/disasm" "$tmp/callers" "$tmp/foreign"; rmdir "$tmp"' EXIT
# The C library's functions, local ones (t) included: musl's own static
# helpers make system calls (start_thread, do_setxid, ...). So a crate's
# function that happens to share such a local name would pass: part of
# why this is a lint.
nm --defined-only "$libc" 2> /dev/null | awk 'NF == 3 && $2 ~ /^[TtWi]$/ { print $3 }' |
    sort -u > "$tmp/libc"
[ -s "$tmp/libc" ] || fail "no functions read from $libc"
objdump -d --no-show-raw-insn "$prog" > "$tmp/disasm" ||
    fail "objdump could not disassemble it"
# The instruction is the last field of its line, alone or after a prefix
# (`rex.W syscall`, `data16 syscall`): "(^|blank)syscall$". int $0x80
# is written `int    $0x80`.
awk '/^[0-9a-f]+ <.*>:$/ { fn = substr($2, 2, length($2) - 3); next }
     /(^|[ \t])(syscall|sysenter)[ \t]*$/ || /[ \t]int[ \t]+\$0x80[ \t]*$/ { print fn }' \
    "$tmp/disasm" | sort -u > "$tmp/callers"
# musl itself makes system calls: none found means the disassembly was
# not what this script expects - refuse rather than pass.
[ -s "$tmp/callers" ] || fail "no system call instruction found at all: the check could not read the disassembly"
comm -23 "$tmp/callers" "$tmp/libc" > "$tmp/foreign"
if [ -s "$tmp/foreign" ]; then
    echo "rust_check_program: $prog: these functions execute a system call themselves, outside Kovalen's musl" >&2
    echo "  (they would reach Kovalen's kernel with a LINUX number; docs/RUST.md section 3.3):" >&2
    sed 's/^/    /' "$tmp/foreign" >&2
    exit 1
fi
