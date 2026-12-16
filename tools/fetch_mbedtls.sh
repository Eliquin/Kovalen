#!/usr/bin/env bash
# =============================================================================
# fetch_mbedtls.sh - Mbed TLS 3.6.8 (the 3.6 long-term-support branch), the
# TLS library of Kovalen's programs (PLAN.md G7c, docs/TLS.md), fetched at a
# fixed version and checked by SHA-256.
#
# Nothing of Mbed TLS is in the repository: the release tarball is kept in
# external/ (ignored by git, kept by `make clean`) and unpacked into
# build/musl/mbedtls by user/musl/mbedtls.mk, which compiles its library
# with Kovalen's musl and our own configuration
# (user/musl/tls/kovalen_mbedtls_config.h). No file of it is changed.
#
#   tools/fetch_mbedtls.sh           fetch the tarball (if it is not already
#                                    there and right) and check it
#   tools/fetch_mbedtls.sh --check   only check what is there (no network)
#
# Where the hash comes from: the release asset mbedtls-3.6.8.tar.bz2 from
# github.com/Mbed-TLS/mbedtls, downloaded on 2026-12-16; its files were
# compared one by one with the project's git tag v3.6.8 (commit
# 82e69999f91126589a28b70dd75b69fbcabe2711, with its "framework"
# submodule) and were the same. Bytes that hash otherwise are refused.
# MBEDTLS_URL=<url> tries one more place first.
#
# Mbed TLS is Apache-2.0 (or GPL-2.0-or-later, at the user's choice: Kovalen
# takes it under Apache-2.0, PLAN.md section 7). Security advisories:
# https://mbed-tls.readthedocs.io/en/latest/security-advisories/ - a fix
# there that this version lacks is a debt row in PLAN.md until it is taken.
# =============================================================================
set -euo pipefail

VERSION="3.6.8"
SHA256="bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/mbedtls-${VERSION}.tar.bz2"
MIRRORS=(
    ${MBEDTLS_URL:+"${MBEDTLS_URL}"}
    "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${VERSION}/mbedtls-${VERSION}.tar.bz2"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_mbedtls: ${FILE} is Mbed TLS ${VERSION} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_mbedtls: ${FILE} is missing or not Mbed TLS ${VERSION}'s release tarball" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_mbedtls: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        echo "fetch_mbedtls: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_mbedtls: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_mbedtls: Mbed TLS ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_mbedtls: no mirror gave Mbed TLS ${VERSION}'s release tarball" >&2
exit 1
