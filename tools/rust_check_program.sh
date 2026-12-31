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
#      The same for `sysenter` and `int $0x80` (both a #GP on Kovalen:
#      the program ends with SIGSEGV).
#      KOVALEN-LIB.A: Kovalen's own C libraries the program links - the
#      musl bridge, libkovalen-musl.a (windows, drawing, sound; docs/
#      MUSL.md section 3.1), whose functions make KOVALEN's system calls
#      through kovalen.h, as every native program does. Their global
#      functions are allowed by name, their local (static) ones by name
#      and size together (a static name need not be unique).
#
# Check 5 is a LINT, not a proof: it reads the disassembly for the three
# instructions, attributes each to the function symbol it lies in, and
# trusts the symbol names. Code that builds a system call at run time, or
# hides one in data, is not seen; what stops such a program is the kernel,
# where every call is checked as any other (docs/RUST.md section 3.3).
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

command -v objdump > /dev/null 2>&1 || fail "objdump (binutils) is needed for the system call check"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/rust_check.XXXXXX")
trap 'rm -f "$tmp/libc" "$tmp/disasm" "$tmp/callers" "$tmp/left" "$tmp/local" "$tmp/sizes" "$tmp/foreign"; rmdir "$tmp"' EXIT
# Allowed by name: every function of the C library, local ones (t)
# included - musl's own static helpers make system calls (start_thread,
# do_setxid, ...), so a crate's function that happens to share such a
# local name would pass: part of why this is a lint - and the global ones
# of Kovalen's libraries (a global name is unique in a static link).
nm --defined-only "$libc" 2> /dev/null | awk 'NF == 3 && $2 ~ /^[TtWi]$/ { print $3 }' |
    sort -u > "$tmp/libc"
[ -s "$tmp/libc" ] || fail "no functions read from $libc"
# And Kovalen's start file beside it (crt1.o): its _start sets a temporary
# thread pointer with one Kovalen system call before musl's start code
# runs (crt_arch.h; audit 14, stack canaries).
crt1=$(dirname "$libc")/crt1.o
if [ -f "$crt1" ]; then
    nm --defined-only "$crt1" 2> /dev/null | awk 'NF == 3 && $2 ~ /^[TtWi]$/ { print $3 }' |
        sort -u -o "$tmp/libc" "$tmp/libc" -
fi
if [ $# -gt 0 ]; then
    nm --defined-only "$@" 2> /dev/null | awk 'NF == 3 && $2 ~ /^[TWi]$/ { print $3 }' |
        sort -u -o "$tmp/libc" "$tmp/libc" -
fi
# Kovalen's libraries' LOCAL (static) functions are allowed only by name
# AND size together: a local name is not unique (another object's static
# function may share it), but the same name with the same code size is
# the library's own function, linked as it was compiled.
: > "$tmp/local"
if [ $# -gt 0 ]; then
    nm -S --defined-only "$@" 2> /dev/null |
        awk 'NF == 4 && $3 == "t" { print $4, $2 }' | sort -u > "$tmp/local"
fi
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
comm -23 "$tmp/callers" "$tmp/libc" > "$tmp/left"
nm -S --defined-only "$prog" 2> /dev/null | awk 'NF == 4 && $3 == "t" { print $4, $2 }' |
    sort -u > "$tmp/sizes"
# What is left: refused unless every copy of that name in the program is
# a local function of one of Kovalen's libraries with the same size.
awk 'FILENAME == ARGV[1] { ok[$0] = 1; next }
     FILENAME == ARGV[2] { n[$1]++; if (($1 " " $2) in ok) good[$1]++; next }
     { if (!($1 in n) || good[$1] != n[$1]) print $1 }' \
    "$tmp/local" "$tmp/sizes" "$tmp/left" > "$tmp/foreign"
if [ -s "$tmp/foreign" ]; then
    echo "rust_check_program: $prog: these functions execute a system call themselves, outside Kovalen's musl" >&2
    echo "  (they would reach Kovalen's kernel with a LINUX number; docs/RUST.md section 3.3):" >&2
    sed 's/^/    /' "$tmp/foreign" >&2
    exit 1
fi
