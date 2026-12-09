#!/usr/bin/env bash
# =============================================================================
# fetch_acpica.sh - the vendored ACPICA (src/drivers/acpica/), pinned.
#
# The kernel's AML interpreter is ACPICA release 20260930, kept in git
# unchanged at upstream's own paths. VENDOR.txt there lists each file
# with its SHA-256 (and what was left out, and why).
#
#   tools/fetch_acpica.sh --check   check the files in the tree (no network)
#   tools/fetch_acpica.sh           fetch them again from the release tag,
#                                   refuse any whose hash differs, and put
#                                   them in place
#
# The files come from a CDN that serves a GitHub repository at a tag
# (ACPICA_BASE to use another place that does, e.g.
# https://raw.githubusercontent.com/acpica/acpica/20260930).
#
# A new release: change TAG, fetch with ACPICA_NEW=1 (takes the files as
# they come and rewrites VENDOR.txt's hashes - read the diff of every one
# before committing), then build and run the AML tests.
# =============================================================================
set -euo pipefail

DIR="src/drivers/acpica"
TAG="20260930"
BASE="${ACPICA_BASE:-https://cdn.jsdelivr.net/gh/acpica/acpica@${TAG}}"
LIST="${DIR}/VENDOR.txt"

[ -f "${LIST}" ] || { echo "fetch_acpica: run from the repository's top (no ${LIST})" >&2; exit 2; }

# The "HASH  PATH" lines of VENDOR.txt.
mapfile -t ENTRIES < <(grep -E '^[0-9a-f]{64}  [A-Za-z0-9_./-]+$' "${LIST}")
[ "${#ENTRIES[@]}" -gt 0 ] || { echo "fetch_acpica: no hashes in ${LIST}" >&2; exit 2; }
for entry in "${ENTRIES[@]}"; do
    case "${entry#*  }" in
        /*|*..*) echo "fetch_acpica: refusing the path ${entry#*  }" >&2; exit 2 ;;
    esac
done

if [ "${1:-}" = "--check" ]; then
    status=0
    for entry in "${ENTRIES[@]}"; do
        hash="${entry%%  *}"; name="${entry#*  }"
        if [ ! -f "${DIR}/${name}" ]; then
            echo "fetch_acpica: ${DIR}/${name} is missing" >&2
            status=1
        elif [ "$(sha256sum < "${DIR}/${name}" | cut -d' ' -f1)" != "${hash}" ]; then
            echo "fetch_acpica: ${DIR}/${name} is not ACPICA ${TAG}'s (SHA-256 differs)" >&2
            status=1
        fi
    done
    # Nothing else may hide among them: every C file and header in the
    # folder must be one of the listed ones.
    while IFS= read -r file; do
        name="${file#"${DIR}"/}"
        if ! printf '%s\n' "${ENTRIES[@]}" | awk -v n="${name}" '$2 == n { found = 1 } END { exit !found }'; then
            echo "fetch_acpica: ${file} is not in VENDOR.txt" >&2
            status=1
        fi
    done < <(find "${DIR}" -type f \( -name '*.c' -o -name '*.h' \) | sort)
    [ "${status}" = 0 ] && echo "fetch_acpica: the vendored ACPICA ${TAG} files are unchanged (${#ENTRIES[@]} files)"
    exit "${status}"
fi

TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT
for entry in "${ENTRIES[@]}"; do
    hash="${entry%%  *}"; name="${entry#*  }"
    mkdir -p "${TMP}/$(dirname "${name}")"
    curl -fsSL -o "${TMP}/${name}" "${BASE}/${name}"
    if [ "${ACPICA_NEW:-0}" != 1 ] &&
       [ "$(sha256sum < "${TMP}/${name}" | cut -d' ' -f1)" != "${hash}" ]; then
        echo "fetch_acpica: ${name} from ${BASE} has the wrong SHA-256; refused" >&2
        exit 1
    fi
done
for entry in "${ENTRIES[@]}"; do
    name="${entry#*  }"
    mkdir -p "${DIR}/$(dirname "${name}")"
    mv -f "${TMP}/${name}" "${DIR}/${name}"
    if [ "${ACPICA_NEW:-0}" = 1 ]; then
        new="$(sha256sum < "${DIR}/${name}" | cut -d' ' -f1)"
        sed -i "s#^[0-9a-f]\{64\}  ${name}\$#${new}  ${name}#" "${LIST}"
    fi
done
echo "fetch_acpica: ACPICA ${TAG} fetched and checked into ${DIR}"
