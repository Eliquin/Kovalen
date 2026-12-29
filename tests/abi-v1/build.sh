#!/usr/bin/env bash
# build.sh - build the "old" version 1 programs of the old-binary check
# (G4b; docs/APPS-SDK.md section 1): abiv1basic, abiv1threads and abiv1more
# (K889: the rest of version 1's safely callable calls).
#
#   tests/abi-v1/build.sh OUT_DIR
#
# They stand for apps built when version 1 was new: the sources include
# nothing of today's tree (abiv1.h says why) and are PINNED - every file
# here must match its line in SHA256SUMS, or nothing is built. They are
# built at test time and never committed as binaries; the kernel test
# `abi_v1_old_binaries_still_run` runs them on the kernel being tested.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?usage: build.sh OUT_DIR}"
mkdir -p "$out"

# The pin: a changed file is a changed "old program". Add a new file (and
# its line) instead; only a new interface version retires these.
if ! (cd "$here" && sha256sum --quiet -c SHA256SUMS); then
    echo "tests/abi-v1: a pinned source changed (see above); add a new file instead" >&2
    exit 1
fi

# Freestanding, no PIE, no stack protector, no red-zone surprises: what
# the user library's programs were built with in version 1.
cflags=(-std=gnu11 -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector
        -fno-stack-check -fno-PIC -fno-PIE -m64 -march=x86-64 -fcf-protection=none
        -fno-stack-clash-protection -fno-asynchronous-unwind-tables -nostdinc)
for program in abiv1basic abiv1threads abiv1more; do
    gcc "${cflags[@]}" -c "$here/$program.c" -o "$out/$program.o"
    ld -nostdlib -static -z max-page-size=0x1000 -T "$here/v1.ld" "$out/$program.o" \
       -o "$out/$program"
done
