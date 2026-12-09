#!/usr/bin/env bash
# =============================================================================
# fetch_sqlite.sh - SQLite 3.55.0, whose own command-line shell (sqlite3)
# is built unchanged with Kovalen's musl (docs/MUSL.md section 8), fetched
# at a fixed version and checked by SHA-256.
#
# Nothing of SQLite is in the repository: the "autoconf" release tarball
# (the amalgamation sqlite3.c, shell.c and their headers) is kept in
# external/ (ignored by git, kept by `make clean`) and unpacked into
# build/musl/sqlite by user/musl/musl.mk, which compiles shell.c and
# sqlite3.c as they are - no patch, no file changed - with
# tools/kovalen-musl-gcc.
#
#   tools/fetch_sqlite.sh           fetch the tarball (if it is not already
#                                   there and right) and check it
#   tools/fetch_sqlite.sh --check   only check what is there (no network)
#
# sqlite.org publishes the tarball's SHA3-256
# (21ba795069fe2197759d1622c281c299e1953c6640c327bc5604e2b0a8367a27);
# the bytes that matched it on 2026-12-09 have the SHA-256 below, which is
# what this script checks. Bytes that hash otherwise are refused.
# SQLITE_URL=<url> tries one more place first.
# =============================================================================
set -euo pipefail

VERSION="3550000"   # 3.55.0
SHA256="1d9c4569215c99f8e8e1c4a8aa405a89105de45bb1ce010a6bfba9dfa74049e8"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/sqlite-autoconf-${VERSION}.tar.gz"
MIRRORS=(
    ${SQLITE_URL:+"${SQLITE_URL}"}
    "https://sqlite.org/2026/sqlite-autoconf-${VERSION}.tar.gz"
    "https://www.sqlite.org/2026/sqlite-autoconf-${VERSION}.tar.gz"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_sqlite: ${FILE} is SQLite ${VERSION} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_sqlite: ${FILE} is missing or not SQLite ${VERSION}'s release tarball" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_sqlite: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        echo "fetch_sqlite: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_sqlite: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_sqlite: SQLite ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_sqlite: no mirror gave SQLite ${VERSION}'s release tarball" >&2
exit 1
