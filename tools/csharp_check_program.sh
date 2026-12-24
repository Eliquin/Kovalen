#!/bin/sh
# =============================================================================
# csharp_check_program.sh PROGRAM LIBC.A [KOVALEN-LIB.A...] - check a C#
# program built for Kovalen (docs/CSHARP.md section 3.2) before it goes on
# an image. Run by user/csharp/csharp.mk after every link; fails loudly,
# naming what is wrong.
#
# First every check of tools/rust_check_program.sh, which are about the
# program as a musl program and not about Rust (docs/RUST.md section 3.3):
# the Kovalen mark, Kovalen's musl (__kv_dispatch), a static executable at
# a fixed address (no PT_INTERP, PT_DYNAMIC or PIE), no segment writable
# and executable, and no `syscall`, `sysenter` or `int $0x80` in any
# function outside Kovalen's musl (and the Kovalen libraries named after
# it). NativeAOT's runtime and System.Native make their system calls
# through musl's functions (and syscall() for futexes and membarrier),
# which the translation layer turns into Kovalen's; one of their own would
# reach the kernel with a LINUX number, so it is refused here.
#
# Then what makes it a Kovalen C# program:
#   6. NativeAOT's code is in it (the __managedcode section): the program
#      was compiled ahead of time, so nothing is compiled while it runs
#      (Kovalen refuses writable and executable memory, K92; a JIT would
#      need it).
#   7. It was built with user/csharp/Kovalen.props: its mark, the runtime
#      setting Kovalen.Props.Version, is baked in (NativeAOT stores runtime
#      settings as NUL-terminated strings, names then values). With it come
#      the garbage collector's settings for Kovalen; without them the GC
#      asks for 256 GiB of addresses at start, more than one Kovalen
#      mapping may be (4 GiB), and the program cannot start. (The values
#      themselves are checked where they matter, inside the running
#      program: cstests gc reads them back with AppContext.GetData.)
#
# Like check 5, these read the file; the guard that holds is the kernel's.
# =============================================================================
set -eu
prog=${1:?usage: csharp_check_program.sh PROGRAM LIBC.A [KOVALEN-LIB.A...]}
here=$(cd "$(dirname "$0")" && pwd)
fail() {
    echo "csharp_check_program: $prog: $*" >&2
    exit 1
}
[ -f "$prog" ] || fail "no such file"
"$here/rust_check_program.sh" "$@" ||
    fail "refused by the musl program checks above (docs/RUST.md section 3.3 lists them)"

readelf -SW "$prog" | grep -q ' __managedcode ' ||
    fail "no __managedcode section: not a NativeAOT program (PublishAot, user/csharp/Kovalen.props)"
tr '\0' '\n' < "$prog" | grep -aqx 'Kovalen\.Props\.Version' ||
    fail "not built with user/csharp/Kovalen.props (no Kovalen.Props.Version setting): build with tools/kovalen-dotnet"
exit 0
