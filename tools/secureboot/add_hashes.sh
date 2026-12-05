#!/usr/bin/env bash
# =============================================================================
# add_hashes.sh - append each file's BLAKE2B hash to its path in limine.conf.
#
#   tools/secureboot/add_hashes.sh <limine.conf> <hashes.b2>  > <new limine.conf>
#
# Limine checks a file it loads against the hash after `#` in its path
# (`path: boot():/boot/kernel.elf#<128 hex digits>`) and refuses to boot
# if they differ. hashes.b2 (b2sum's format, made by the GNUmakefile) has
# the hash of every boot file under its path on the stick; the list
# itself is loaded as /boot/limine/hashes.b2, and its own hash is
# computed here. Every `boot():` path must get a hash: one that has none
# is an error, so no file is ever loaded unchecked by mistake.
# =============================================================================
set -euo pipefail
CONF="${1:?usage: add_hashes.sh limine.conf hashes.b2}"
LIST="${2:?usage: add_hashes.sh limine.conf hashes.b2}"
list_hash="$(b2sum "$LIST" | cut -d' ' -f1)"

awk -v list_hash="$list_hash" -v list_path="/boot/limine/hashes.b2" '
    NR == FNR { if (NF == 2) hash[$2] = $1; next }
    /^[ \t]*#/ || index($0, "boot():") == 0 { print; next }
    /^[ \t]*(kernel_path|path|module_path)[ \t]*:/ {
        p = index($0, "boot():")
        path = substr($0, p + 7)
        sub(/[ \t]+$/, "", path)
        if (index(path, "#") > 0) { print; next }        # already has one
        h = path == list_path ? list_hash : hash[path]
        if (h == "") {
            printf "add_hashes: no hash for %s (line %d of %s)\n", path, FNR, FILENAME > "/dev/stderr"
            failed = 1
            next
        }
        print substr($0, 1, p + 6) path "#" h
        next
    }
    {
        printf "add_hashes: boot(): outside a path line can not be hash-checked (line %d): %s\n",
               FNR, $0 > "/dev/stderr"
        failed = 1
    }
    END { exit failed }
' "$LIST" "$CONF"
