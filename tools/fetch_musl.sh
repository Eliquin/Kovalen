#!/usr/bin/env bash
# =============================================================================
# fetch_musl.sh - musl 1.2.5, the C library Kovalen's ported programs use,
# fetched at a fixed version and checked by SHA-256 (PLAN.md section 7).
#
# The repository keeps only Kovalen's overlay, patches and build files
# (user/musl/, docs/MUSL.md); musl's own source is downloaded once into
# external/ (ignored by git, kept by `make clean`) and unpacked into
# build/musl/ by the GNUmakefile.
#
#   tools/fetch_musl.sh           fetch the release tarball (if it is not
#                                 already there and right) and check it
#   tools/fetch_musl.sh --check   only check what is there (no network)
#
# THE MIRRORS
# Every place below serves the SAME release tarball, byte for byte (the
# SHA-256 is that of musl.libc.org/releases/musl-1.2.5.tar.gz; Debian's
# "orig" tarball is upstream's unchanged). They are tried in order and the
# first whose bytes hash right is kept; anything else is refused. A
# snapshot from git.musl-libc.org's web view is NOT the same file (it is
# made on the fly), so it is not on the list. MUSL_URL=<url> tries one
# more place first.
# =============================================================================
set -euo pipefail

VERSION="1.2.5"
SHA256="a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/musl-${VERSION}.tar.gz"
MIRRORS=(
    ${MUSL_URL:+"${MUSL_URL}"}
    "https://musl.libc.org/releases/musl-${VERSION}.tar.gz"
    "https://www.musl-libc.org/releases/musl-${VERSION}.tar.gz"
    "https://deb.debian.org/debian/pool/main/m/musl/musl_${VERSION}.orig.tar.gz"
    "https://distfiles.gentoo.org/distfiles/musl-${VERSION}.tar.gz"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_musl: ${FILE} is musl ${VERSION} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_musl: ${FILE} is missing or not musl ${VERSION}'s release tarball" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_musl: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        echo "fetch_musl: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_musl: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_musl: musl ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_musl: no mirror gave musl ${VERSION}'s release tarball" >&2
exit 1
