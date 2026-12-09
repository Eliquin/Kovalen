#!/usr/bin/env bash
# =============================================================================
# fetch_libc_test.sh - libc-test, musl's test suite, at a fixed commit, every
# file checked by SHA-256 (docs/MUSL.md, "libc-test").
#
# musl's own git server (git.musl-libc.org) does not answer from the build
# machines, so the source comes from a mirror of it on GitHub
# (kraj/libc-test), through jsDelivr's CDN (or GitHub's raw files), FILE BY
# FILE at a fixed commit. user/musl/libc-test/SHA256SUMS lists every file
# the build uses with its SHA-256: a file whose bytes differ is refused,
# whichever server sent it. Nothing of libc-test is in the repository; it is
# kept in external/ (ignored by git, kept by `make clean`).
#
#   tools/fetch_libc_test.sh           fetch what is missing or wrong, check all
#   tools/fetch_libc_test.sh --check   only check what is there (no network)
# =============================================================================
set -euo pipefail

REV="b7ec467969a53756258778fa7d9b045f912d1c93"
SUMS="user/musl/libc-test/SHA256SUMS"
DIR="${EXTERNAL_DIR:-external}/libc-test-${REV}"
BASES=(
    "https://cdn.jsdelivr.net/gh/kraj/libc-test@${REV}"
    "https://raw.githubusercontent.com/kraj/libc-test/${REV}"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

check_only=0
[ "${1:-}" = "--check" ] && check_only=1
fetched=0
bad=0
while read -r sum path; do
    case "${sum}" in ''|'#'*) continue ;; esac
    case "${path}" in
        src/*) ;;
        *) echo "fetch_libc_test: ${SUMS}: odd path ${path}" >&2; exit 2 ;;
    esac
    case "${path}" in *..*) echo "fetch_libc_test: ${SUMS}: odd path ${path}" >&2; exit 2 ;; esac
    file="${DIR}/${path}"
    if [ -f "${file}" ] && [ "$(sha256 "${file}")" = "${sum}" ]; then
        continue
    fi
    if [ "${check_only}" = 1 ]; then
        echo "fetch_libc_test: ${file} is missing or wrong" >&2
        bad=1
        continue
    fi
    command -v curl >/dev/null 2>&1 || { echo "fetch_libc_test: curl is needed" >&2; exit 2; }
    mkdir -p "$(dirname "${file}")"
    ok=0
    for base in "${BASES[@]}"; do
        rm -f "${file}.part"
        if curl -fsSL --retry 2 --max-time 120 -o "${file}.part" "${base}/${path}" &&
           [ "$(sha256 "${file}.part")" = "${sum}" ]; then
            mv -f "${file}.part" "${file}"
            ok=1
            break
        fi
    done
    rm -f "${file}.part"
    if [ "${ok}" = 0 ]; then
        echo "fetch_libc_test: no server gave ${path} with the right SHA-256" >&2
        bad=1
    else
        fetched=$((fetched + 1))
    fi
done < "${SUMS}"
[ "${bad}" = 0 ] || exit 1
echo "fetch_libc_test: libc-test ${REV:0:12} in ${DIR} (${fetched} files fetched, all SHA-256 checked)"
