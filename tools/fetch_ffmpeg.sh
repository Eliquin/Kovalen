#!/usr/bin/env bash
# =============================================================================
# fetch_ffmpeg.sh - FFmpeg 9.1, whose libraries (libavutil, libavcodec,
# libavformat, libswscale, libswresample) are built unchanged with
# Kovalen's musl for video playback (docs/MUSL.md section 8.5), fetched at
# a fixed version and checked by SHA-256.
#
# Nothing of FFmpeg is in the repository: the release tarball is kept in
# external/ (ignored by git, kept by `make clean`) and unpacked into
# build/musl/ffmpeg by user/musl/ffmpeg.mk - no patch, no file changed.
#
#   tools/fetch_ffmpeg.sh           fetch the tarball (if it is not already
#                                   there and right) and check it
#   tools/fetch_ffmpeg.sh --check   only check what is there (no network)
#
# The SHA-256 is that of the tarball whose detached signature
# (ffmpeg-9.1.tar.xz.asc, next to it on ffmpeg.org) was checked on
# 2026-12-10 with FFmpeg's release signing key, FCF9 86EA 15E6 E293 A564
# 4F10 B432 2F04 D676 58D8 (https://ffmpeg.org/ffmpeg-devel.asc): "Good
# signature from FFmpeg release signing key". FFmpeg publishes no checksum
# file; the signature is what it publishes. Bytes that hash otherwise are
# refused. FFMPEG_URL=<url> tries one more place first. (GitHub's release
# pages refuse this build machine; ffmpeg.org works.)
# =============================================================================
set -euo pipefail

VERSION="9.1"
SHA256="1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/ffmpeg-${VERSION}.tar.xz"
MIRRORS=(
    ${FFMPEG_URL:+"${FFMPEG_URL}"}
    "https://ffmpeg.org/releases/ffmpeg-${VERSION}.tar.xz"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_ffmpeg: ${FILE} is FFmpeg ${VERSION} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_ffmpeg: ${FILE} is missing or not FFmpeg ${VERSION}'s release tarball" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_ffmpeg: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 600 -o "${tmp}" "${url}"; then
        echo "fetch_ffmpeg: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_ffmpeg: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_ffmpeg: FFmpeg ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_ffmpeg: no mirror gave FFmpeg ${VERSION}'s release tarball" >&2
exit 1
