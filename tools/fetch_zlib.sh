#!/usr/bin/env bash
# =============================================================================
# fetch_zlib.sh - zlib 1.3.1, whose own minigzip is built unchanged with
# Kovalen's musl (docs/MUSL.md section 8), fetched at a fixed version and
# checked by SHA-256.
#
# Nothing of zlib is in the repository: the release tarball is kept in
# external/ (ignored by git, kept by `make clean`) and unpacked into
# build/musl/zlib by user/musl/musl.mk. minigzip is built from it as it is - no
# patch, no file changed - with tools/kovalen-musl-gcc.
#
#   tools/fetch_zlib.sh           fetch the tarball (if it is not already
#                                there and right) and check it
#   tools/fetch_zlib.sh --check   only check what is there (no network)
#
# Both places serve the same release tarball (zlib's own release on
# GitHub, and zlib.net's archive of earlier versions); the SHA-256 is the
# one both gave on 2026-12-09 and zlib's release notes publish. Bytes that
# hash otherwise are refused. ZLIB_URL=<url>
# tries one more place first.
# =============================================================================
set -euo pipefail

VERSION="1.3.1"
SHA256="9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/zlib-${VERSION}.tar.gz"
MIRRORS=(
    ${ZLIB_URL:+"${ZLIB_URL}"}
    "https://github.com/madler/zlib/releases/download/v${VERSION}/zlib-${VERSION}.tar.gz"
    "https://zlib.net/fossils/zlib-${VERSION}.tar.gz"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_zlib: ${FILE} is zlib ${VERSION} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_zlib: ${FILE} is missing or not zlib ${VERSION}'s release tarball" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_zlib: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        echo "fetch_zlib: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_zlib: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_zlib: zlib ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_zlib: no mirror gave zlib ${VERSION}'s release tarball" >&2
exit 1
