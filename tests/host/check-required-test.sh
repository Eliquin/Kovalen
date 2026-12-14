#!/usr/bin/env bash
# =============================================================================
# check-required-test.sh - the build's check of a stick's required files
# (tools/secureboot/check_required.sh), tried on made-up sticks.
#
#   tests/host/check-required-test.sh <work folder>      (make host-tests)
#
# A complete stick passes; a stick that lacks a required file - not on it,
# not in its list of hashes, not loaded by one of its boot entries - or a
# service file of the tree fails, naming the file; a boot_policy.c whose
# list can't be read fails too (never "nothing to check"). The list is
# the real one, read from src/boot/boot_policy.c.
# =============================================================================
set -euo pipefail
WORK="${1:?usage: check-required-test.sh WORK_FOLDER}"
CHECK=tools/secureboot/check_required.sh
POLICY=src/boot/boot_policy.c
failures=0

fail() { echo "FAIL: $*"; failures=$((failures + 1)); }

mkdir -p "$WORK"
find "$WORK" -mindepth 1 -delete

# The list itself: read, and holding what it must.
mapfile -t required < <("$CHECK" --list "$POLICY")
[ ${#required[@]} -ge 10 ] || fail "--list read only ${#required[@]} paths from $POLICY"
for p in /boot/kernel.elf /boot/bin/initk /boot/res/services/securityk.conf; do
    printf '%s\n' "${required[@]}" | grep -qxF "$p" || fail "--list lacks $p"
done
# As many as boot_policy.c has quoted lines inside the array.
expected=$(awk '/boot_policy_required\[\][ \t]*=/{i=1;next} i&&/NULL,/{exit} i&&/"/{n++} END{print n}' "$POLICY")
[ "${#required[@]}" -eq "$expected" ] || fail "--list read ${#required[@]} paths, the array has $expected"

# A services folder of the "tree", with one file the required list doesn't name.
SERVICES="$WORK/services"
mkdir -p "$SERVICES"
for name in accountk securityk sessionk netk; do
    printf '[service]\nprogram = "%s"\n' "$name" > "$SERVICES/$name.conf"
done

# make_stick FOLDER: a complete stick, two boot entries.
make_stick() {
    local stick="$1" path
    mkdir -p "$stick/boot/limine"
    local all=("${required[@]}")
    for f in "$SERVICES"/*.conf; do all+=("/boot/res/services/${f##*/}"); done
    : > "$stick/boot/limine/hashes.b2"
    {
        echo "timeout: 3"
        for entry in Kovalen "Kovalen (console)"; do
            echo "/$entry"
            echo "    protocol: limine"
            echo "    path: boot():/boot/kernel.elf#$(printf '%0128d' 0)"
            for path in $(printf '%s\n' "${all[@]}" | sort -u); do
                [ "$path" = /boot/kernel.elf ] && continue
                echo "    module_path: boot():$path#$(printf '%0128d' 1)"
            done
        done
    } > "$stick/boot/limine/limine.conf"
    for path in $(printf '%s\n' "${all[@]}" | sort -u); do
        mkdir -p "$stick$(dirname "$path")"
        echo "content of $path" > "$stick$path"
        printf '%s  %s\n' "$(printf '%0128d' 2)" "$path" >> "$stick/boot/limine/hashes.b2"
    done
}

# expect_fail NAME STICK SERVICES POLICY WORD: the check must fail and say WORD.
expect_fail() {
    local name="$1" out
    if out=$("$CHECK" "$2" "$4" "$3" 2>&1); then
        fail "$name: passed"
    elif ! grep -qF -- "$5" <<< "$out"; then
        fail "$name: failed without naming '$5':"$'\n'"$out"
    else
        echo "ok: $name"
    fi
}

STICK="$WORK/stick"
make_stick "$STICK"
if out=$("$CHECK" "$STICK" "$POLICY" "$SERVICES" 2>&1); then
    echo "ok: a complete stick passes"
else
    fail "a complete stick failed:"$'\n'"$out"
fi

# 1. A required file not on the stick.
make_stick "$WORK/s1"
rm "$WORK/s1/boot/res/services/securityk.conf"
expect_fail "securityk.conf not on the stick" "$WORK/s1" "$SERVICES" "$POLICY" \
    "/boot/res/services/securityk.conf: not on the stick"

# 2. A required program not in the list of hashes.
make_stick "$WORK/s2"
grep -vF ' /boot/bin/initk' "$WORK/s2/boot/limine/hashes.b2" > "$WORK/s2/list" || true
mv "$WORK/s2/list" "$WORK/s2/boot/limine/hashes.b2"
expect_fail "initk not in the list" "$WORK/s2" "$SERVICES" "$POLICY" \
    "/boot/bin/initk: not in the list of hashes"

# 3. Loaded by one boot entry of two.
make_stick "$WORK/s3"
awk '/module_path: boot\(\):\/boot\/bin\/login#/ && !done { done = 1; next } { print }' \
    "$WORK/s3/boot/limine/limine.conf" > "$WORK/s3/conf"
mv "$WORK/s3/conf" "$WORK/s3/boot/limine/limine.conf"
expect_fail "login loaded by one entry of two" "$WORK/s3" "$SERVICES" "$POLICY" \
    "/boot/bin/login: loaded by 1 of the 2 boot entries"

# 4. A service file of the tree that the stick lacks (not a required one).
make_stick "$WORK/s4"
printf '[service]\nprogram = "diskk"\n' > "$WORK/services-more.conf"
mkdir -p "$WORK/services4"
cp "$SERVICES"/*.conf "$WORK/services4/"
cp "$WORK/services-more.conf" "$WORK/services4/diskk.conf"
expect_fail "a service file of the tree missing" "$WORK/s4" "$WORK/services4" "$POLICY" \
    "/boot/res/services/diskk.conf: not on the stick"

# 5. The kernel missing.
make_stick "$WORK/s5"
rm "$WORK/s5/boot/kernel.elf"
expect_fail "the kernel not on the stick" "$WORK/s5" "$SERVICES" "$POLICY" \
    "/boot/kernel.elf: not on the stick"

# 6. A boot_policy.c whose list can't be read: no NULL end, no array.
sed '/boot_policy_required\[\] = {/,/NULL,/{/NULL,/d}' "$POLICY" > "$WORK/no-null.c"
expect_fail "a list without its NULL" "$STICK" "$SERVICES" "$WORK/no-null.c" \
    "can't read boot_policy_required[]"
echo 'int nothing;' > "$WORK/no-array.c"
expect_fail "no list at all" "$STICK" "$SERVICES" "$WORK/no-array.c" \
    "can't read boot_policy_required[]"

if [ "$failures" -gt 0 ]; then
    echo "check-required-test: $failures failure(s)"
    exit 1
fi
echo "check-required-test: all passed"
