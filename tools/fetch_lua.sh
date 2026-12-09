#!/usr/bin/env bash
# =============================================================================
# fetch_lua.sh - Lua 5.4.7, the real, unmodified program built with
# Kovalen's musl (docs/MUSL.md section 8.3), fetched at a fixed version and
# checked by SHA-256.
#
# Nothing of Lua is in the repository: the release tarball is kept in
# external/ (ignored by git, kept by `make clean`) and unpacked into
# build/musl/lua by user/musl/musl.mk. Lua is built from it as it is - no
# patch, no file changed - with tools/kovalen-musl-gcc.
#
#   tools/fetch_lua.sh           fetch the tarball (if it is not already
#                                there and right) and check it
#   tools/fetch_lua.sh --check   only check what is there (no network)
#
# Both places serve the same release tarball (lua.org's own and its
# mirror at PUC-Rio); the SHA-256 is the one lua.org publishes for
# lua-5.4.7.tar.gz. Bytes that hash otherwise are refused. LUA_URL=<url>
# tries one more place first.
# =============================================================================
set -euo pipefail

VERSION="5.4.7"
SHA256="9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/lua-${VERSION}.tar.gz"
MIRRORS=(
    ${LUA_URL:+"${LUA_URL}"}
    "https://www.lua.org/ftp/lua-${VERSION}.tar.gz"
    "https://www.tecgraf.puc-rio.br/lua/mirror/ftp/lua-${VERSION}.tar.gz"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_lua: ${FILE} is Lua ${VERSION} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_lua: ${FILE} is missing or not Lua ${VERSION}'s release tarball" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_lua: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        echo "fetch_lua: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_lua: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_lua: Lua ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_lua: no mirror gave Lua ${VERSION}'s release tarball" >&2
exit 1
