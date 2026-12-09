#!/usr/bin/env bash
# =============================================================================
# musl_check_syscalls.sh - no Linux system call may be left in Kovalen's musl.
#
# Every `syscall` instruction in the library must be one of the
# translation layer's (user/musl/overlay/: kovalen_syscall.h's __kv_raw*,
# the assembly replacements listed in user/musl/remove.list). This looks at
# the source musl's Makefile actually compiles for x86-64 - the generic
# files and those under */x86_64/ - and fails if any other file holds the
# instruction, in assembly or in inline asm. Run after every library build
# (user/musl/musl.mk), so a new musl version, a patch or a removed overlay
# file can't quietly bring one back.
#
#   tools/musl_check_syscalls.sh build/musl/src
# =============================================================================
set -euo pipefail
SRC="${1:?usage: musl_check_syscalls.sh <musl source tree>}"
[ -d "${SRC}/src" ] || { echo "musl_check_syscalls: ${SRC} is not a musl tree" >&2; exit 2; }
OVERLAY="$(cd "$(dirname "$0")/.." && pwd)/user/musl/overlay"

bad=0
while IFS= read -r file; do
    rel="${file#"${SRC}"/}"
    # The translation layer's own files are where the instruction belongs.
    [ -f "${OVERLAY}/${rel}" ] && continue
    echo "musl_check_syscalls: ${rel} makes a Linux system call (not translated)" >&2
    bad=1
done < <(
    # Only what is built for x86-64: generic directories and x86_64 ones.
    find "${SRC}/src" "${SRC}/crt" "${SRC}/arch/x86_64" "${SRC}/arch/generic" \
         -type f \( -name '*.s' -o -name '*.S' -o -name '*.c' -o -name '*.h' \) |
    awk -F/ '{
        keep = 1
        for (i = 1; i < NF; i++)
            if ($i ~ /^(aarch64|arm|i386|loongarch64|m68k|microblaze|mips|mips64|mipsn32|or1k|powerpc|powerpc64|riscv32|riscv64|s390x|sh|x32)$/)
                keep = 0
        if (keep) print
    }' |
    xargs grep -lE '^[[:space:]]*syscall([[:space:]]|$)|"([[:space:]]|\\t)*syscall([[:space:]]|\\n|;|")' 2>/dev/null || true
)
if [ "${bad}" = 0 ]; then
    echo "  MUSL no untranslated system calls"
fi
exit "${bad}"
