#!/usr/bin/env bash
# =============================================================================
# fetch_tcc.sh - TinyCC (tcc), the C compiler Kovalen can run itself, built
# unchanged with Kovalen's musl (docs/MUSL.md section 8), fetched at a
# fixed commit and checked.
#
# TinyCC has had no release since 0.9.27 (2017); its maintained branch is
# "mob" on repo.or.cz. This takes one fixed commit of it (0.9.28rc, the
# one current on 2026-12-09) and checks it twice: git checks the commit
# id (every file's bytes are under it), and the SHA-256 of the source as
# `git archive` writes it is compared too. The source is kept as
# external/tinycc-COMMIT.tar (ignored by git, kept by `make clean`) and
# unpacked into build/musl/tcc by user/musl/musl.mk - no patch, no file
# changed.
#
#   tools/fetch_tcc.sh           fetch it (if it is not already there and
#                                right) and check it
#   tools/fetch_tcc.sh --check   only check what is there (no network)
#
# TCC_GIT=<url> tries one more place first.
# =============================================================================
set -euo pipefail

COMMIT="79ba990875c3c316f8cd06672896063e38f40887"
SHA256="3635b594bfe0c4b44bb2a036dbcc91a9f0402c370bfea5d958a180ac6959ae7d"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/tinycc-${COMMIT}.tar"
MIRRORS=(
    ${TCC_GIT:+"${TCC_GIT}"}
    "https://repo.or.cz/tinycc.git"
    "https://github.com/TinyCC/tinycc.git"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_tcc: ${FILE} is TinyCC ${COMMIT:0:12} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_tcc: ${FILE} is missing or not TinyCC ${COMMIT:0:12}" >&2
    exit 1
fi
command -v git >/dev/null 2>&1 || { echo "fetch_tcc: git is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="$(mktemp -d "${DIR}/.tinycc-XXXXXX")"
trap 'find "${tmp}" -delete' EXIT
for url in "${MIRRORS[@]}"; do
    [ -d "${tmp}/git" ] && find "${tmp}/git" -delete
    if ! git clone -q --no-checkout "${url}" "${tmp}/git" 2>/dev/null; then
        echo "fetch_tcc: could not clone ${url}" >&2
        continue
    fi
    if [ "$(git -C "${tmp}/git" rev-parse --verify -q "${COMMIT}^{commit}")" != "${COMMIT}" ]; then
        echo "fetch_tcc: ${url} has no commit ${COMMIT}: refused" >&2
        continue
    fi
    git -C "${tmp}/git" archive --format=tar --prefix=tinycc/ "${COMMIT}" > "${tmp}/src.tar"
    got="$(sha256 "${tmp}/src.tar")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_tcc: ${url}'s commit archives to SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}/src.tar" "${FILE}"
    echo "fetch_tcc: TinyCC ${COMMIT:0:12} from ${url}, commit and SHA-256 checked, in ${FILE}"
    exit 0
done
echo "fetch_tcc: no place gave TinyCC ${COMMIT}" >&2
exit 1
