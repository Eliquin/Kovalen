#!/usr/bin/env bash
# =============================================================================
# fetch_dav1d.sh - dav1d 1.5.5, VideoLAN's AV1 decoder, which FFmpeg's
# libavcodec uses for AV1 (docs/MUSL.md section 8.5); built unchanged with
# Kovalen's musl as libdav1d.a, fetched at a fixed version and checked by
# SHA-256.
#
# Nothing of dav1d is in the repository: the release tarball is kept in
# external/ (ignored by git, kept by `make clean`) and unpacked into
# build/musl/dav1d by user/musl/ffmpeg.mk - no patch, no file changed.
#
#   tools/fetch_dav1d.sh           fetch the tarball (if it is not already
#                                  there and right) and check it
#   tools/fetch_dav1d.sh --check   only check what is there (no network)
#
# The SHA-256 is the one VideoLAN publishes beside the tarball
# (dav1d-1.5.5.tar.xz.sha256), and the tarball's detached signature
# (dav1d-1.5.5.tar.xz.asc) was checked on 2026-12-10 with the VideoLAN
# Release Signing Key, 65F7 C6B4 206B D057 A7EB 7378 7180 713B E58D 1ADC:
# "Good signature" (gpg notes the key's expiry date has passed; the key
# is the one VideoLAN still signs its releases with). Bytes that hash
# otherwise are refused. DAV1D_URL=<url> tries one more place first.
# =============================================================================
set -euo pipefail

VERSION="1.5.5"
SHA256="ca96b1d0ba3f01f55de7231d775892b64994ba061aaeeaaa4f662a390b3abf9e"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/dav1d-${VERSION}.tar.xz"
MIRRORS=(
    ${DAV1D_URL:+"${DAV1D_URL}"}
    "https://downloads.videolan.org/pub/videolan/dav1d/${VERSION}/dav1d-${VERSION}.tar.xz"
    "https://download.videolan.org/pub/videolan/dav1d/${VERSION}/dav1d-${VERSION}.tar.xz"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_dav1d: ${FILE} is dav1d ${VERSION} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_dav1d: ${FILE} is missing or not dav1d ${VERSION}'s release tarball" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_dav1d: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        echo "fetch_dav1d: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_dav1d: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_dav1d: dav1d ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_dav1d: no mirror gave dav1d ${VERSION}'s release tarball" >&2
exit 1
