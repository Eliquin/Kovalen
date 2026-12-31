#!/usr/bin/env bash
# =============================================================================
# fetch_inter.sh - Inter 4.1 (Rasmus Andersson; SIL Open Font License 1.1,
# fonts/LICENSE-Inter.txt), the typeface Kovalen's font files are drawn
# from, fetched at a fixed version and checked by SHA-256.
#
# Nothing of Inter is in the repository but the font files drawn from it
# (res/fonts/*.kfp, made by tools/make_font.py and committed, so a build
# needs neither this script nor Python). Run this before make_font.py, to
# draw a font file again or add a size:
#
#   tools/fetch_inter.sh           fetch the release zip into external/ (if
#                                  it is not already there and right),
#                                  check it, and unpack the .otf files
#                                  make_font.py reads into build/fonts/inter
#   tools/fetch_inter.sh --check   only check what is there (no network)
#
#   python3 tools/make_font.py display res/fonts/display.kfp build/fonts/inter
#
# The release lives on GitHub; the SHA-256 below is that of Inter-4.1.zip
# as downloaded on 31 December 2026 (it re-draws the Display 120 clock face
# of December 2026 byte for byte). Bytes that hash otherwise are refused.
# INTER_URL=<url> tries one more place first (a mirror of the same zip).
# =============================================================================
set -euo pipefail

VERSION="4.1"
SHA256="9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/Inter-${VERSION}.zip"
OUT="${INTER_OUT:-build/fonts/inter}"
MIRRORS=(
    ${INTER_URL:+"${INTER_URL}"}
    "https://github.com/rsms/inter/releases/download/v${VERSION}/Inter-${VERSION}.zip"
)
# The faces make_font.py draws (its FONTS and DISPLAY_FONTS lists).
MEMBERS=(
    extras/otf/Inter-Regular.otf
    extras/otf/Inter-SemiBold.otf
    extras/otf/InterDisplay-Regular.otf
    extras/otf/InterDisplay-Light.otf
    extras/otf/InterDisplay-Medium.otf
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
    python3 -I - "${FILE}" "${OUT}" "${MEMBERS[@]}" <<'EOF'
import os, sys, zipfile
zip_path, out, members = sys.argv[1], sys.argv[2], sys.argv[3:]
with zipfile.ZipFile(zip_path) as z:
    for name in members:
        data = z.read(name)
        target = os.path.join(out, os.path.basename(name))
        with open(target + ".part", "wb") as fh:
            fh.write(data)
        os.replace(target + ".part", target)
EOF
    echo "fetch_inter: ${#MEMBERS[@]} faces unpacked into ${OUT}"
}

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_inter: ${FILE} is Inter ${VERSION} (SHA-256 checked)"
    [ "${1:-}" = "--check" ] || unpack
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_inter: ${FILE} is missing or not Inter ${VERSION}'s release zip" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_inter: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 600 -o "${tmp}" "${url}"; then
        echo "fetch_inter: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_inter: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_inter: Inter ${VERSION} from ${url}, SHA-256 checked, in ${FILE}"
    unpack
    exit 0
done
rm -f "${tmp}"
echo "fetch_inter: no place gave Inter ${VERSION}'s release zip" >&2
exit 1
