#!/usr/bin/env bash
# =============================================================================
# fetch_miniz.sh - the vendored miniz (user/lib/kondensar/miniz/), pinned.
#
# Kondensar's DEFLATE engines are miniz 3.0.2's tdefl and tinfl, kept in
# git unchanged. VENDOR.txt there lists each file with its SHA-256.
#
#   tools/fetch_miniz.sh --check   check the files in the tree (no network)
#   tools/fetch_miniz.sh           fetch them again from the release tag,
#                                  refuse any whose hash differs, and put
#                                  them in place
#
# The files come from a CDN that serves a GitHub repository at a tag
# (MINIZ_BASE to use another place that does).
# =============================================================================
set -euo pipefail

DIR="user/lib/kondensar/miniz"
TAG="3.0.2"
BASE="${MINIZ_BASE:-https://cdn.jsdelivr.net/gh/richgel999/miniz@${TAG}}"
LIST="${DIR}/VENDOR.txt"

[ -f "${LIST}" ] || { echo "fetch_miniz: run from the repository's top (no ${LIST})" >&2; exit 2; }

# The "HASH  NAME" lines of VENDOR.txt.
mapfile -t ENTRIES < <(grep -E '^[0-9a-f]{64}  [A-Za-z0-9_.]+$' "${LIST}")
[ "${#ENTRIES[@]}" -gt 0 ] || { echo "fetch_miniz: no hashes in ${LIST}" >&2; exit 2; }

if [ "${1:-}" = "--check" ]; then
    status=0
    for entry in "${ENTRIES[@]}"; do
        hash="${entry%%  *}"; name="${entry#*  }"
        if [ "$(sha256sum < "${DIR}/${name}" | cut -d' ' -f1)" != "${hash}" ]; then
            echo "fetch_miniz: ${DIR}/${name} is not miniz ${TAG}'s (SHA-256 differs)" >&2
            status=1
        fi
    done
    [ "${status}" = 0 ] && echo "fetch_miniz: the vendored miniz ${TAG} files are unchanged"
    exit "${status}"
fi

TMP="$(mktemp -d)"
trap 'rm -f "${TMP}"/*; rmdir "${TMP}"' EXIT
for entry in "${ENTRIES[@]}"; do
    hash="${entry%%  *}"; name="${entry#*  }"
    curl -fsSL -o "${TMP}/${name}" "${BASE}/${name}"
    if [ "$(sha256sum < "${TMP}/${name}" | cut -d' ' -f1)" != "${hash}" ]; then
        echo "fetch_miniz: ${name} from ${BASE} has the wrong SHA-256; refused" >&2
        exit 1
    fi
done
for entry in "${ENTRIES[@]}"; do
    name="${entry#*  }"
    mv -f "${TMP}/${name}" "${DIR}/${name}"
done
echo "fetch_miniz: miniz ${TAG} fetched and checked into ${DIR}"
