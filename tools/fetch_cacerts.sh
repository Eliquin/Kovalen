#!/usr/bin/env bash
# =============================================================================
# fetch_cacerts.sh - the root certificates Kovalen trusts for TLS (PLAN.md
# G7c, docs/TLS.md): Mozilla's list of certificate authorities, as curl's
# project extracts it into one PEM file, fetched at a fixed date and checked
# by SHA-256.
#
# The file is not in the repository: it is kept in external/ (ignored by
# git) and copied unchanged onto the boot image as /boot/res/certs/roots.pem,
# which Kovalen shows as /res/certs/roots.pem. Like every boot file it is
# hash checked at boot (src/boot/verified_boot.c): a changed file is left
# out, and then every TLS connection is refused ("no root certificates").
#
#   tools/fetch_cacerts.sh           fetch the file (if it is not already
#                                    there and right) and check it
#   tools/fetch_cacerts.sh --check   only check what is there (no network)
#
# Where the hash comes from: curl.se publishes cacert-DATE.pem.sha256 next
# to each file; on 2026-12-16 it named the SHA-256 below, and the download
# matched it. Mozilla's data of 2026-12-03 (113 roots). The file is under
# the Mozilla Public License 2.0, shipped unchanged (its notice goes into
# /res/licenses with the others). Update it with a new DATE and SHA256 when
# Mozilla adds or removes a root - and at once when it distrusts one.
# CACERTS_URL=<url> tries one more place first.
# =============================================================================
set -euo pipefail

DATE="2026-12-03"
SHA256="e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/cacert-${DATE}.pem"
MIRRORS=(
    ${CACERTS_URL:+"${CACERTS_URL}"}
    "https://curl.se/ca/cacert-${DATE}.pem"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_cacerts: ${FILE} is Mozilla's roots of ${DATE} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_cacerts: ${FILE} is missing or not Mozilla's roots of ${DATE}" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_cacerts: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 120 -o "${tmp}" "${url}"; then
        echo "fetch_cacerts: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_cacerts: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_cacerts: Mozilla's roots of ${DATE} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_cacerts: no mirror gave Mozilla's roots of ${DATE}" >&2
exit 1
