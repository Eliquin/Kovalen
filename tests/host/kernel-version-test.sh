#!/usr/bin/env bash
# =============================================================================
# kernel-version-test.sh - the kernel version file's reader
# (tools/kernel_version.sh, PLAN.md section 6 "Versioning") tried on good
# and damaged files.
#
#   tests/host/kernel-version-test.sh <work folder>         (make host-tests)
#
# The repository's own kernel-version.txt must read cleanly. A file with
# older generations below the first line gives the first line. Each kind
# of damage must be refused, naming the rule: a missing or empty file, a
# bad line anywhere, a symbol instead of a name, leading zeros, spaces, a
# Windows line end, an element listed twice.
# =============================================================================
set -euo pipefail
WORK="${1:?usage: kernel-version-test.sh WORK_FOLDER}"
mkdir -p "$WORK"
find "$WORK" -mindepth 1 -delete
failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }

# good CONTENT WANT: the reader must print WANT.
good() {
    local out
    printf '%b' "$1" > "$WORK/v.txt"
    if ! out=$(tools/kernel_version.sh "$WORK/v.txt" 2>&1); then
        fail "refused a good file ($1): $out"
    elif [ "$out" != "$2" ]; then
        fail "read \"$out\" from ($1), want \"$2\""
    fi
}
# bad CONTENT TEXT: the reader must refuse, and its message must hold TEXT.
bad() {
    local out
    printf '%b' "$1" > "$WORK/v.txt"
    if out=$(tools/kernel_version.sh "$WORK/v.txt" 2>&1); then
        fail "accepted a damaged file ($1): $out"
    elif ! grep -qF -- "$2" <<<"$out"; then
        fail "refused ($1) without saying \"$2\": $out"
    fi
}

if ! real=$(tools/kernel_version.sh kernel-version.txt 2>&1); then
    fail "the repository's kernel-version.txt: $real"
fi

good 'Helium-830\n' Helium-830
good 'Helium-830' Helium-830
good 'Lithium-1\nHelium-912\nHydrogen-40\n' Lithium-1
good 'Beryllium-0\n' Beryllium-0
bad '' 'is empty'
bad 'helium-830\n' 'line 1'
bad 'He-830\n' 'not an element'
bad 'Kovalium-3\n' 'not an element'
bad 'Aluminium-3\n' 'not an element'
good 'Aluminum-3\n' Aluminum-3
bad 'Helium 830\n' 'line 1'
bad 'Helium-0830\n' 'line 1'
bad 'Helium-830 \n' 'line 1'
bad 'Helium-830\r\n' 'line 1'
bad 'Helium-\n' 'line 1'
bad 'Helium-830\n\n' 'line 2'
bad 'Lithium-1\nHelium-x\n' 'line 2'
bad 'Lithium-1\nLithium-0\n' 'repeats the element Lithium'
rm -f "$WORK/v.txt"
out=$(tools/kernel_version.sh "$WORK/v.txt" 2>&1) && fail "accepted a missing file"
grep -qF "missing" <<<"$out" || fail "refused a missing file without saying so: $out"

if [ "$failures" -ne 0 ]; then
    echo "kernel-version-test: $failures failure(s)"
    exit 1
fi
echo "kernel-version-test: all checks passed"
