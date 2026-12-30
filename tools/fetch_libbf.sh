#!/usr/bin/env bash
# =============================================================================
# fetch_libbf.sh - LibBF 2025-06-03, Fabrice Bellard's arbitrary precision
# floating point library (MIT), the maths engine under KCalculator
# (docs/KCALCULATOR.md section 5), fetched at a fixed version and checked by
# SHA-256.
#
# Nothing of LibBF is in the repository: the release tarball is kept in
# external/ (ignored by git, kept by `make clean`) and unpacked into
# build/musl/libbf by user/musl/musl.mk. Only libbf.c, libbf.h, cutils.c and
# cutils.h are built, as they are - no patch, no file changed - with
# tools/kovalen-musl-gcc (and with the host's gcc for the host checks and
# the fuzzer).
#
#   tools/fetch_libbf.sh           fetch the tarball (if it is not already
#                                  there and right) and check it
#   tools/fetch_libbf.sh --check   only check what is there (no network)
#
# The one place that serves it is bellard.org; the SHA-256 below is that of
# the 2025-06-03 release as downloaded on 29 December 2026. Bytes that hash
# otherwise are refused. LIBBF_URL=<url> tries one more place first (a
# mirror of the same tarball).
# =============================================================================
set -euo pipefail

VERSION="2025-06-03"
SHA256="4b23394d67a4a3c3266a38b66831094523fffb5d01974a5c05a0327b36b0a340"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/libbf-${VERSION}.tar.gz"
MIRRORS=(
    ${LIBBF_URL:+"${LIBBF_URL}"}
    "https://bellard.org/libbf/libbf-${VERSION}.tar.gz"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_libbf: ${FILE} is LibBF ${VERSION} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_libbf: ${FILE} is missing or not LibBF ${VERSION}'s release tarball" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_libbf: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        echo "fetch_libbf: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_libbf: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_libbf: LibBF ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_libbf: no place gave LibBF ${VERSION}'s release tarball" >&2
exit 1
