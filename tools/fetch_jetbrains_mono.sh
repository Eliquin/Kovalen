#!/usr/bin/env bash
# =============================================================================
# fetch_jetbrains_mono.sh - JetBrains Mono 2.304 (JetBrains s.r.o.; SIL
# Open Font License 1.1, fonts/LICENSE-JetBrainsMono.txt), the typeface of
# Kovalen's Mono fonts (Terminal, Notepad), fetched at a fixed version and
# checked by SHA-256.
#
# Nothing of JetBrains Mono is in the repository but the font file drawn
# from it (res/fonts/fonts.kfp, made by tools/make_font.py and committed).
# Run this before make_font.py, to draw the Mono fonts again or give them
# more characters (K1449):
#
#   tools/fetch_jetbrains_mono.sh          fetch the release zip into
#                                          external/ (if not already there
#                                          and right), check it, and unpack
#                                          JetBrainsMono-Regular.ttf into
#                                          build/fonts/inter (make_font.py's
#                                          FONTS_DIR, beside Inter's faces)
#   tools/fetch_jetbrains_mono.sh --check  only check what is there
#
# The SHA-256 below is that of JetBrainsMono-2.304.zip as downloaded from
# the project's GitHub release on 1 January 2027. It re-draws the Mono
# fonts committed before it (recorded then as "2020") glyph for glyph but
# for 3-4 per size (a hinting change), so make_font.py's `extend` keeps the
# committed glyphs and draws only the characters they lack. Bytes that
# hash otherwise are refused. JBM_URL=<url> tries one more place first (a
# mirror of the same zip).
# =============================================================================
set -euo pipefail

VERSION="2.304"
SHA256="6f6376c6ed2960ea8a963cd7387ec9d76e3f629125bc33d1fdcd7eb7012f7bbf"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/JetBrainsMono-${VERSION}.zip"
OUT="${JBM_OUT:-build/fonts/inter}"
MIRRORS=(
    ${JBM_URL:+"${JBM_URL}"}
    "https://github.com/JetBrains/JetBrainsMono/releases/download/v${VERSION}/JetBrainsMono-${VERSION}.zip"
)
# The face make_font.py draws (its FONTS list's "mono").
MEMBERS=(
    fonts/ttf/JetBrainsMono-Regular.ttf
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

unpack() {
    mkdir -p "${OUT}"
    # Python's zipfile, run isolated (-I), takes only the named members
    # and writes them by their base name: no path from the zip is used.
    python3 -I - "${FILE}" "${OUT}" "${MEMBERS[@]}" <<'PY'
import os, sys, zipfile
zip_path, out, members = sys.argv[1], sys.argv[2], sys.argv[3:]
with zipfile.ZipFile(zip_path) as z:
    for name in members:
        data = z.read(name)
        target = os.path.join(out, os.path.basename(name))
        with open(target + ".part", "wb") as fh:
            fh.write(data)
        os.replace(target + ".part", target)
PY
    echo "fetch_jetbrains_mono: ${#MEMBERS[@]} face unpacked into ${OUT}"
}

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_jetbrains_mono: ${FILE} is JetBrains Mono ${VERSION} (SHA-256 checked)"
    [ "${1:-}" = "--check" ] || unpack
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_jetbrains_mono: ${FILE} is missing or not JetBrains Mono ${VERSION}'s release zip" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_jetbrains_mono: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 600 -o "${tmp}" "${url}"; then
        echo "fetch_jetbrains_mono: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_jetbrains_mono: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_jetbrains_mono: JetBrains Mono ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    unpack
    exit 0
done
rm -f "${tmp}"
echo "fetch_jetbrains_mono: no place gave JetBrains Mono ${VERSION}'s release zip" >&2
exit 1
