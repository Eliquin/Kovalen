#!/usr/bin/env bash
# =============================================================================
# check_required.sh - refuse a boot stick that lacks a file it can't boot
# without.
#
#   tools/secureboot/check_required.sh <staged stick> <boot_policy.c> <services folder>
#   tools/secureboot/check_required.sh --list <boot_policy.c>
#
# A release kernel stops at the rescue console when one of its critical
# files is missing (src/boot/boot_policy.c, boot_policy_required[]); a
# stick without a service file starts without that service (initk only
# starts what res/services/ holds). Either is found on the laptop, at the
# boot - too late. So the GNUmakefile runs this on every staged stick
# (make_iso, before it is packed) and the build fails instead, naming
# each file that is missing.
#
# THE ONE LIST: the required files are read from boot_policy_required[]
# in boot_policy.c itself - the quoted paths from the line that declares
# it down to its NULL - so the kernel's list and the build's can never
# drift apart. A list this script can't read (no such array, no NULL
# end, no path) is an error too, never "nothing to check".
#
# Each required file and each res/services/*.conf of the source tree must
#   1. be on the stick (<stick>/boot/...),
#   2. be in its list of hashes (<stick>/boot/limine/hashes.b2): the kernel
#      checks every file against it, and refuses an unlisted critical one,
#   3. be loaded by every boot entry of <stick>/boot/limine/limine.conf
#      (the kernel as `path:`, the rest as `module_path:`): a file on the
#      stick that Limine doesn't load is not there for the kernel.
# --list prints the required paths, one per line (for the tests).
# =============================================================================
set -euo pipefail

usage() {
    echo "usage: check_required.sh <stick folder> <boot_policy.c> <services folder>" >&2
    echo "       check_required.sh --list <boot_policy.c>" >&2
    exit 2
}

# The quoted paths of boot_policy_required[], one per line; fails if the
# array can't be found or read.
required_list() {
    awk '
        /boot_policy_required\[\][ \t]*=[ \t]*\{/ { inside = 1; next }
        inside && /^[ \t]*NULL[ \t]*,/ { ended = 1; exit }
        inside {
            line = $0
            while (match(line, /"[^"]*"/)) {
                print substr(line, RSTART + 1, RLENGTH - 2)
                found++
                line = substr(line, RSTART + RLENGTH)
            }
        }
        END { if (!ended || found == 0) exit 1 }
    ' "$1"
}

if [ "${1:-}" = "--list" ]; then
    [ $# -eq 2 ] || usage
    required_list "$2" || { echo "check_required: can't read boot_policy_required[] in $2" >&2; exit 1; }
    exit 0
fi
[ $# -eq 3 ] || usage
STICK="$1"
POLICY="$2"
SERVICES="$3"

if ! required=$(required_list "$POLICY"); then
    echo "error: check_required: can't read boot_policy_required[] in $POLICY" >&2
    echo "  (the array, its quoted paths and the NULL that ends it)" >&2
    exit 1
fi
[ -d "$SERVICES" ] || { echo "error: check_required: no folder $SERVICES" >&2; exit 1; }

LIST="$STICK/boot/limine/hashes.b2"
CONF="$STICK/boot/limine/limine.conf"
for f in "$LIST" "$CONF"; do
    [ -f "$f" ] || { echo "error: check_required: the stick has no $f" >&2; exit 1; }
done

# The boot entries: one kernel path line each.
entries=$(grep -cE '^[[:space:]]*(kernel_path|path)[[:space:]]*:[[:space:]]*boot\(\):/boot/kernel\.elf(#|[[:space:]]*$)' "$CONF" || true)
if [ "$entries" -eq 0 ]; then
    echo "error: check_required: $CONF has no entry that loads /boot/kernel.elf" >&2
    exit 1
fi

wanted="$required"
shopt -s nullglob
for service in "$SERVICES"/*.conf; do
    wanted+=$'\n'"/boot/res/services/${service##*/}"
done
shopt -u nullglob

problems=()
while IFS= read -r path; do
    [ -n "$path" ] || continue
    if [ ! -f "$STICK$path" ]; then
        problems+=("$path: not on the stick")
        continue
    fi
    if ! awk -v p="$path" '$2 == p || $2 == "*" p { found = 1 } END { exit !found }' "$LIST"; then
        problems+=("$path: not in the list of hashes (boot/limine/hashes.b2)")
    fi
    if [ "$path" = /boot/kernel.elf ]; then
        continue                        # its entries were counted above
    fi
    loads=$(grep -cE "^[[:space:]]*module_path[[:space:]]*:[[:space:]]*boot\(\):$(printf '%s' "$path" | sed 's/[.[\*^$/]/\\&/g')(#|[[:space:]]*$)" "$CONF" || true)
    if [ "$loads" -lt "$entries" ]; then
        problems+=("$path: loaded by $loads of the $entries boot entries in limine.conf")
    fi
done <<< "$(printf '%s\n' "$wanted" | sort -u)"

if [ ${#problems[@]} -gt 0 ]; then
    echo "error: the stick $STICK lacks files it can't boot without:" >&2
    for p in "${problems[@]}"; do
        echo "    $p" >&2
    done
    echo "  (the required files are boot_policy_required[] in $POLICY, and every" >&2
    echo "  service file in $SERVICES: a release kernel stops at the rescue console" >&2
    echo "  without one, and initk never starts a service whose file is missing)" >&2
    exit 1
fi
