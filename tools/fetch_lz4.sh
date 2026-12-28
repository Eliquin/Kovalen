#!/usr/bin/env bash
# =============================================================================
# fetch_lz4.sh - the vendored LZ4 block library (src/lib/lz4/), pinned.
#
# Compressed memory (K851, docs/COMPRESSED_MEMORY.md) uses LZ4 1.10.0's
# block format, kept in git unchanged. VENDOR.txt lists each file with its
# SHA-256.
#
#   tools/fetch_lz4.sh --check   check the files in the tree (no network)
#   tools/fetch_lz4.sh           fetch them again from the release tag,
#                                refuse any whose hash differs, put them
#                                in place
#
# LZ4_BASE: another place serving the repository at the tag.
# =============================================================================
set -euo pipefail

DIR="src/lib/lz4"
TAG="v1.10.0"
BASE="${LZ4_BASE:-https://cdn.jsdelivr.net/gh/lz4/lz4@${TAG}}"
LIST="${DIR}/VENDOR.txt"

[ -f "${LIST}" ] || { echo "fetch_lz4: run from the repository's top (no ${LIST})" >&2; exit 2; }
mapfile -t ENTRIES < <(grep -E '^[0-9a-f]{64}  [A-Za-z0-9_.-]+$' "${LIST}")
[ "${#ENTRIES[@]}" -eq 3 ] || { echo "fetch_lz4: expected 3 hashes in ${LIST}" >&2; exit 2; }

# Where each file comes from upstream.
upstream() {
    case "$1" in
        lz4.c|lz4.h) echo "lib/$1" ;;
        LICENSE.BSD-2-Clause) echo "lib/LICENSE" ;;
        *) echo "fetch_lz4: unknown file $1" >&2; exit 2 ;;
    esac
}

status=0
if [ "${1:-}" = "--check" ]; then
    for entry in "${ENTRIES[@]}"; do
        hash="${entry%%  *}"; name="${entry#*  }"
        if [ ! -f "${DIR}/${name}" ]; then
            echo "fetch_lz4: ${DIR}/${name} is missing" >&2; status=1
        elif [ "$(sha256sum < "${DIR}/${name}" | cut -d' ' -f1)" != "${hash}" ]; then
            echo "fetch_lz4: ${DIR}/${name} is not LZ4 ${TAG}'s (SHA-256 differs)" >&2; status=1
        fi
    done
    # Nothing else may hide among them.
    while IFS= read -r file; do
        case "$(basename "${file}")" in
            lz4.c|lz4.h) ;;
            *) echo "fetch_lz4: ${file} is not in VENDOR.txt" >&2; status=1 ;;
        esac
    done < <(find "${DIR}" -type f \( -name '*.c' -o -name '*.h' \))
    exit "${status}"
fi

TMP="$(mktemp -d)"
trap 'find "${TMP}" -type f -delete; rmdir "${TMP}"' EXIT
for entry in "${ENTRIES[@]}"; do
    hash="${entry%%  *}"; name="${entry#*  }"
    curl -sSfL -o "${TMP}/${name}" "${BASE}/$(upstream "${name}")"
    if [ "$(sha256sum < "${TMP}/${name}" | cut -d' ' -f1)" != "${hash}" ]; then
        echo "fetch_lz4: ${name} from ${BASE} differs from VENDOR.txt: refused" >&2
        exit 1
    fi
done
for entry in "${ENTRIES[@]}"; do
    name="${entry#*  }"
    cp "${TMP}/${name}" "${DIR}/${name}"
done
echo "fetch_lz4: LZ4 ${TAG} in place"
