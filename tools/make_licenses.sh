#!/usr/bin/env bash
# =============================================================================
# make_licenses.sh - the licence notices the stick carries, as /res/licenses
#                    (PLAN.md K259).
#
# The stick carries programs built from other people's code. Their
# licences (MIT, BSD, zlib, the fonts' OFL and Apache, Intel's firmware
# licence) ask that the notice go with every copy, so the build puts each
# one on the stick, next to an index of what is there:
#
#   OUT/INDEX.txt    every component: name, version, licence, what of the
#                    stick it is in, where its source comes from, and the
#                    file with its licence text. Settings -> About reads
#                    it (user/programs/settings/page_about.c) and a host
#                    check and a KTEST check it lists everything
#                    (tests/host/licenses_check.py, src/fs/licenses_test.c)
#   OUT/NAME.txt     one per component: a short header, then the licence
#                    text exactly as the component ships it
#
# Where each text comes from - never typed in here, always the
# component's own file:
#   musl, zlib       COPYRIGHT / LICENSE in the release tarball (external/)
#   Lua              the notice at the end of src/lua.h (Lua's tarball
#                    has no licence file; its readme.html points there)
#   SQLite           the public-domain blessing at the top of sqlite3.c
#   LibBF            the MIT notice at the top of libbf.c (its tarball has
#                    no licence file; readme.txt says "MIT license")
#   Mbed TLS         LICENSE in the release tarball (Apache-2.0, chosen
#                    from its Apache/GPL dual licence)
#   Mozilla's roots  the notice at the top of the PEM file itself (MPL-2.0;
#                    the file ships unchanged as /res/certs/roots.pem)
#   Limine          LICENSE of the binary release (limine/, cloned by make)
#   shim             Debian's copyright file from the shim-signed package
#                    (tools/fetch_shim.sh puts it in shim/, SHA-256 checked)
#   ACPICA, miniz    the LICENSE files kept in the tree with their sources
#   Inter, JetBrains the licences in fonts/
#   font8x8          public domain: the note in src/lib/font.c
#   Wi-Fi firmware   LICENCE.iwlwifi_firmware (tools/fetch_firmware.sh),
#                    only with --firmware (the stick has firmware only
#                    when it was fetched)
# Versions are read from the fetch scripts, so they can't drift.
#
# TinyCC, FFmpeg and dav1d are not on the stick: tcc.kapp and video.kapp
# are apps of Kovalen-apps, built apart, that carry their own notices
# (tcc/tcc.mk and video/video.mk there). The index lists them with where their
# texts are once the apps are installed.
#
# Usage: tools/make_licenses.sh OUT_DIR [--firmware]
#        (from the repository's top; LIMINE_DIR, SHIM_DIR, FIRMWARE_DIR,
#        EXTERNAL_DIR, LIMINE_VERSION and MUSL_SHIPPED may be set)
# =============================================================================
set -euo pipefail

if [ $# -lt 1 ] || [ $# -gt 2 ] || { [ $# -eq 2 ] && [ "$2" != "--firmware" ]; }; then
    echo "usage: $0 OUT_DIR [--firmware]" >&2
    exit 2
fi
OUT="$1"
WITH_FIRMWARE=0
[ $# -eq 2 ] && WITH_FIRMWARE=1

LIMINE_DIR="${LIMINE_DIR:-limine}"
SHIM_DIR="${SHIM_DIR:-shim}"
FIRMWARE_DIR="${FIRMWARE_DIR:-firmware}"
EXTERNAL_DIR="${EXTERNAL_DIR:-external}"
LIMINE_VERSION="${LIMINE_VERSION:-$(sed -n 's/^LIMINE_VERSION := *//p' GNUmakefile)}"
MUSL_SHIPPED="${MUSL_SHIPPED:-lua muslbench minigzip sqlite3 muslwindow muslframes fetch kui-lua kcalc}"
WHERE="/res/licenses"

# A variable's value in a fetch script: NAME="value".
script_value() {
    local value
    value="$(sed -n "s/^$2=\"\([^\"]*\)\".*/\1/p" "tools/$1" | head -n 1)"
    if [ -z "$value" ]; then
        echo "make_licenses: no $2 in tools/$1" >&2
        exit 1
    fi
    printf '%s' "$value"
}
need() {
    if [ ! -s "$1" ]; then
        echo "make_licenses: $1 is missing (${2})" >&2
        exit 1
    fi
}

MUSL_VERSION="$(script_value fetch_musl.sh VERSION)"
MUSL_SHA="$(script_value fetch_musl.sh SHA256)"
LUA_VERSION="$(script_value fetch_lua.sh VERSION)"
LUA_SHA="$(script_value fetch_lua.sh SHA256)"
ZLIB_VERSION="$(script_value fetch_zlib.sh VERSION)"
ZLIB_SHA="$(script_value fetch_zlib.sh SHA256)"
SQLITE_NUMBER="$(script_value fetch_sqlite.sh VERSION)"
SQLITE_SHA="$(script_value fetch_sqlite.sh SHA256)"
MBEDTLS_VERSION="$(script_value fetch_mbedtls.sh VERSION)"
MBEDTLS_SHA="$(script_value fetch_mbedtls.sh SHA256)"
LIBBF_VERSION="$(script_value fetch_libbf.sh VERSION)"
LIBBF_SHA="$(script_value fetch_libbf.sh SHA256)"
CACERTS_DATE="$(script_value fetch_cacerts.sh DATE)"
CACERTS_SHA="$(script_value fetch_cacerts.sh SHA256)"
# TinyCC: the commit Kovalen-apps' tcc/fetch_tcc.sh fetches.
TCC_COMMIT="79ba990875c3c316f8cd06672896063e38f40887"
FFMPEG_VERSION="$(script_value fetch_ffmpeg.sh VERSION)"
FFMPEG_SHA="$(script_value fetch_ffmpeg.sh SHA256)"
DAV1D_VERSION="$(script_value fetch_dav1d.sh VERSION)"
DAV1D_SHA="$(script_value fetch_dav1d.sh SHA256)"
ACPICA_TAG="$(script_value fetch_acpica.sh TAG)"
LZ4_TAG="$(script_value fetch_lz4.sh TAG)"
MINIZ_TAG="$(script_value fetch_miniz.sh TAG)"
FIRMWARE_TAG="$(script_value fetch_firmware.sh TAG)"
SHIM_PACKAGE="$(sed -n 's/.*shim-signed_\([^_]*\)_amd64\.deb.*/\1/p' tools/fetch_shim.sh | head -n 1)"
# SQLite numbers its releases XYYZZPP: 3550000 is 3.55.0.
SQLITE_VERSION="$((10#${SQLITE_NUMBER:0:1})).$((10#${SQLITE_NUMBER:1:2})).$((10#${SQLITE_NUMBER:3:2}))"

MUSL_TAR="$EXTERNAL_DIR/musl-$MUSL_VERSION.tar.gz"
LUA_TAR="$EXTERNAL_DIR/lua-$LUA_VERSION.tar.gz"
ZLIB_TAR="$EXTERNAL_DIR/zlib-$ZLIB_VERSION.tar.gz"
SQLITE_TAR="$EXTERNAL_DIR/sqlite-autoconf-$SQLITE_NUMBER.tar.gz"
need "$MUSL_TAR" "tools/fetch_musl.sh fetches it"
need "$LUA_TAR" "tools/fetch_lua.sh fetches it"
need "$ZLIB_TAR" "tools/fetch_zlib.sh fetches it"
need "$SQLITE_TAR" "tools/fetch_sqlite.sh fetches it"
LIBBF_TAR="$EXTERNAL_DIR/libbf-$LIBBF_VERSION.tar.gz"
need "$LIBBF_TAR" "tools/fetch_libbf.sh fetches it"
MBEDTLS_TAR="$EXTERNAL_DIR/mbedtls-$MBEDTLS_VERSION.tar.bz2"
CACERTS_PEM="$EXTERNAL_DIR/cacert-$CACERTS_DATE.pem"
need "$MBEDTLS_TAR" "tools/fetch_mbedtls.sh fetches it"
need "$CACERTS_PEM" "tools/fetch_cacerts.sh fetches it"
need "$LIMINE_DIR/LICENSE" "make clones Limine"
need "$SHIM_DIR/copyright" "tools/fetch_shim.sh fetches it"
need src/drivers/acpica/LICENSE.BSD-3-Clause "in the tree"
need src/lib/lz4/LICENSE.BSD-2-Clause "in the tree"
need user/lib/kondensar/miniz/LICENSE "in the tree"
need fonts/LICENSE-Inter.txt "in the tree"
need fonts/LICENSE-JetBrainsMono.txt "in the tree"
if [ "$WITH_FIRMWARE" = 1 ]; then
    need "$FIRMWARE_DIR/LICENCE.iwlwifi_firmware" "tools/fetch_firmware.sh fetches it"
fi

mkdir -p "$OUT"
work="$(mktemp -d "${TMPDIR:-/tmp}/kovalen-licenses.XXXXXX")"
trap 'rm -rf "$work"' EXIT

# The musl programs on the stick, as /bin paths: "/bin/lua, /bin/muslbench".
musl_programs="$(printf '/bin/%s\n' $MUSL_SHIPPED | paste -sd, - | sed 's/,/, /g')"

# write_text NAME "Title" "version" "licence" "used in" "source" < licence text
# One OUT/NAME.txt: a header saying what it covers, then the text.
write_text() {
    local file="$work/$1.txt"
    cat > "$work/$1.text"
    # Every text must have come through (a sed that matched nothing would
    # leave only the header).
    if [ "$(wc -l < "$work/$1.text")" -lt 3 ]; then
        echo "make_licenses: $1's licence text came out empty" >&2
        exit 1
    fi
    {
        # The header folded at 76 columns, for Notepad without word wrap.
        {
            case "$3" in
                [0-9]*) printf '%s %s - %s\n' "$2" "$3" "$4" ;;
                *)      printf '%s (version: %s) - %s\n' "$2" "$3" "$4" ;;
            esac
            printf 'On this stick: %s\n' "$5"
            printf 'Source: %s\n' "$6"
        } | fold -s -w 76 | sed 's/ *$//'
        printf '%s\n\n' "----------------------------------------------------------------------"
        cat "$work/$1.text"
    } > "$file"
}

# index NAME "Title" "version" "licence" "used in" "source" "text path"
# One entry of INDEX.txt (blank-line separated "key: value" lines).
index() {
    {
        printf '\nname:    %s\n' "$2"
        printf 'version: %s\n' "$3"
        printf 'licence: %s\n' "$4"
        printf 'used in: %s\n' "$5"
        printf 'source:  %s\n' "$6"
        printf 'text:    %s\n' "$7"
    } >> "$work/INDEX.txt"
}

# component NAME "Title" "version" "licence" "used in" "source" < text
component() {
    write_text "$@"
    index "$@" "$WHERE/$1.txt"
}

cat > "$work/INDEX.txt" <<'EOF'
# Kovalen: the third-party components on this stick, and their licences.
#
# Kovalen itself is under the MIT licence. The parts below are other
# people's work, used under their own licences; each one's licence text is
# the file named by "text:", in this folder. Settings -> About lists them
# too ("Third-party licences"). Nothing here was changed unless it says so.
#
# Entries are separated by a blank line; each line is "key: value".
EOF

# --- the boot loaders --------------------------------------------------------
component limine "Limine" "$(echo "$LIMINE_VERSION" | sed "s/^v//; s/-binary$//")" "BSD-2-Clause" \
    "the boot loader (/boot/limine, and EFI/BOOT); the kernel's src/limine.h is 0BSD" \
    "https://github.com/limine-bootloader/limine, the prebuilt release branch $LIMINE_VERSION (cloned by the GNUmakefile)" \
    < "$LIMINE_DIR/LICENSE"
component shim "shim and MokManager" "16.1 (Debian shim-signed $SHIM_PACKAGE)" "BSD-2-Clause" \
    "the Secure Boot loader (EFI/BOOT/BOOTX64.EFI) and MokManager (mmx64.efi), Debian's signed binaries unchanged" \
    "https://github.com/rhboot/shim; the binaries from Debian's packages, SHA-256 checked by tools/fetch_shim.sh; the text is Debian's copyright file for them" \
    < "$SHIM_DIR/copyright"

# --- in the kernel -----------------------------------------------------------
component acpica "ACPICA" "$ACPICA_TAG" "BSD-3-Clause (from its BSD/GPL dual licence)" \
    "the kernel: the ACPI AML interpreter, unchanged" \
    "https://github.com/acpica/acpica, tag $ACPICA_TAG; kept in Kovalen's tree (src/drivers/acpica, tools/fetch_acpica.sh --check)" \
    < src/drivers/acpica/LICENSE.BSD-3-Clause
component lz4 "LZ4" "$LZ4_TAG" "BSD-2-Clause" \
    "the kernel: compressed memory (the block format), unchanged" \
    "https://github.com/lz4/lz4, tag $LZ4_TAG; kept in Kovalen's tree (src/lib/lz4, tools/fetch_lz4.sh --check)" \
    < src/lib/lz4/LICENSE.BSD-2-Clause
component font8x8 "font8x8" "no releases" "Public domain" \
    "the kernel's 8x8 console font (src/lib/font.c)" \
    "https://github.com/dhepper/font8x8" <<'EOF'
The 8x8 font data is public domain, by Daniel Hepper, based on Marcel
Sondaar's work and IBM's public domain VGA fonts. No licence applies and
no notice is required; this note is here as a credit.
EOF

# --- the fonts of the graphical programs ------------------------------------
component inter "Inter" "not recorded (2016-2023)" "SIL Open Font License 1.1" \
    "the sans-serif fonts of the graphical programs (/res/fonts/fonts.kfp and two built-in sizes)" \
    "https://github.com/rsms/inter (drawn into bitmaps by tools/make_font.py)" \
    < fonts/LICENSE-Inter.txt
component jetbrains-mono "JetBrains Mono" "2020 release and 2.304 (K1449's letters)" "Apache License 2.0 and SIL Open Font License 1.1" \
    "the monospaced font of the graphical programs (/res/fonts/fonts.kfp and two built-in sizes)" \
    "https://github.com/JetBrains/JetBrainsMono (drawn into bitmaps by tools/make_font.py)" \
    < fonts/LICENSE-JetBrainsMono.txt

# --- in the programs ---------------------------------------------------------
component miniz "miniz" "$MINIZ_TAG" "MIT" \
    "Kondensar's DEFLATE (zip, gzip, app packages), in every program with Kondensar's library" \
    "https://github.com/richgel999/miniz, tag $MINIZ_TAG; kept in Kovalen's tree (user/lib/kondensar/miniz, tools/fetch_miniz.sh --check)" \
    < user/lib/kondensar/miniz/LICENSE
tar -xzOf "$MUSL_TAR" "musl-$MUSL_VERSION/COPYRIGHT" > "$work/musl.in"
component musl "musl" "$MUSL_VERSION" "MIT" \
    "the C library linked into $musl_programs (with Kovalen's overlay, user/musl/)" \
    "https://musl.libc.org/releases/musl-$MUSL_VERSION.tar.gz, SHA-256 $MUSL_SHA (tools/fetch_musl.sh)" \
    < "$work/musl.in"
# Lua's notice is the comment at the end of lua.h: the lines from its
# Copyright line to the closing row of stars, without the "* " margin.
tar -xzOf "$LUA_TAR" "lua-$LUA_VERSION/src/lua.h" |
    sed -n '/^\* Copyright (C) .* Lua\.org/,/^\*\*\*\*\*/p' | sed '$d' |
    sed 's/^\* \{0,1\}//' > "$work/lua.in"
component lua "Lua" "$LUA_VERSION" "MIT" \
    "/bin/lua, built unchanged with musl; /bin/kui-lua, Kovalen UI's runner of apps written in Lua (each such app carries a copy, with this notice)" \
    "https://www.lua.org/ftp/lua-$LUA_VERSION.tar.gz, SHA-256 $LUA_SHA (tools/fetch_lua.sh); the text is the notice at the end of src/lua.h" \
    < "$work/lua.in"
tar -xzOf "$ZLIB_TAR" "zlib-$ZLIB_VERSION/LICENSE" > "$work/zlib.in"
component zlib "zlib" "$ZLIB_VERSION" "zlib License" \
    "/bin/minigzip (zlib's own example program), built unchanged with musl" \
    "https://github.com/madler/zlib/releases/download/v$ZLIB_VERSION/zlib-$ZLIB_VERSION.tar.gz, SHA-256 $ZLIB_SHA (tools/fetch_zlib.sh)" \
    < "$work/zlib.in"
# LibBF's notice: the opening comment of libbf.c, from its copyright line
# to the end of the MIT text.
tar -xzOf "$LIBBF_TAR" "libbf-$LIBBF_VERSION/libbf.c" |
    sed -n '/^ \* Copyright (c) .* Fabrice Bellard/,/^ \*\//p' | sed '$d' |
    sed 's/^ \* \{0,1\}//' > "$work/libbf.in"
component libbf "LibBF" "$LIBBF_VERSION" "MIT" \
    "/bin/kcalc (KCalculator): libbf.c and cutils.c, built with musl and two memory-leak fixes (tools/libbf/)" \
    "https://bellard.org/libbf/libbf-$LIBBF_VERSION.tar.gz, SHA-256 $LIBBF_SHA (tools/fetch_libbf.sh); the text is the notice at the top of libbf.c" \
    < "$work/libbf.in"
# SQLite's blessing: sqliteInt.h's opening comment inside sqlite3.c, from
# "The author disclaims" to its last "May you" line (only the first of
# its many copies: every file of the amalgamation repeats it).
tar -xzOf "$SQLITE_TAR" "sqlite-autoconf-$SQLITE_NUMBER/sqlite3.c" > "$work/sqlite3.c"
awk '/^\*\* The author disclaims copyright/ { on = 1 }
     on { sub(/^\*\* ?/, ""); print }
     on && /May you share freely/ { exit }' "$work/sqlite3.c" > "$work/sqlite.in"
component sqlite "SQLite" "$SQLITE_VERSION" "Public domain" \
    "/bin/sqlite3 (SQLite's own shell, shell.c and sqlite3.c), built unchanged with musl" \
    "https://sqlite.org/2026/sqlite-autoconf-$SQLITE_NUMBER.tar.gz, SHA-256 $SQLITE_SHA (tools/fetch_sqlite.sh)" \
    < "$work/sqlite.in"

tar -xjOf "$MBEDTLS_TAR" "mbedtls-$MBEDTLS_VERSION/LICENSE" > "$work/mbedtls.in"
component mbedtls "Mbed TLS" "$MBEDTLS_VERSION" "Apache License 2.0 (from its Apache-2.0/GPL-2.0+ choice)" \
    "TLS for /bin/fetch and every program linking kv_tls (libkvtls.a), built unchanged with musl" \
    "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MBEDTLS_VERSION/mbedtls-$MBEDTLS_VERSION.tar.bz2, SHA-256 $MBEDTLS_SHA (tools/fetch_mbedtls.sh)" \
    < "$work/mbedtls.in"
# The roots' notice: the "##" header of the PEM file, without the marks.
sed -n '/^##/!q; s/^## \{0,1\}//; s/^#$//; p' "$CACERTS_PEM" > "$work/roots.in"
component mozilla-roots "Mozilla's root certificates" "$CACERTS_DATE" "Mozilla Public License 2.0" \
    "/res/certs/roots.pem, unchanged: the authorities TLS trusts" \
    "https://curl.se/ca/cacert-$CACERTS_DATE.pem (extracted from Mozilla's certdata.txt), SHA-256 $CACERTS_SHA (tools/fetch_cacerts.sh)" \
    < "$work/roots.in"

# FFmpeg and dav1d are not on the stick (K332): avtest, which links them,
# goes on the test ISO only, and the Video Player is video.kapp, an app
# installed apart that carries their notices, the exact sources and how to
# relink (Kovalen-apps, video/video.mk). The index says so, like TinyCC.
index ffmpeg "FFmpeg" "$FFMPEG_VERSION" "LGPL 2.1 or later" \
    "not on the stick: video.kapp, an app installed apart, links FFmpeg's libraries statically and carries their notices" \
    "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz, SHA-256 $FFMPEG_SHA (tools/fetch_ffmpeg.sh)" \
    "/InstalledApps/video/licenses/ffmpeg-COPYING.LGPLv2.1"
index dav1d "dav1d" "$DAV1D_VERSION" "BSD-2-Clause" \
    "not on the stick: video.kapp, an app installed apart, carries the AV1 decoder and its notice" \
    "https://downloads.videolan.org/pub/videolan/dav1d/$DAV1D_VERSION/dav1d-$DAV1D_VERSION.tar.xz, SHA-256 $DAV1D_SHA (tools/fetch_dav1d.sh)" \
    "/InstalledApps/video/licenses/dav1d.txt"

# --- firmware ------------------------------------------------------------------
if [ "$WITH_FIRMWARE" = 1 ]; then
    component iwlwifi-firmware "Intel Wi-Fi firmware" "linux-firmware $FIRMWARE_TAG" \
        "Intel's redistribution licence" \
        "/boot/firmware: the firmware of Intel's Wi-Fi 6 AX201 (iwlwifi-Qu*-77.ucode), unchanged" \
        "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git, tag $FIRMWARE_TAG, SHA-256 checked by tools/fetch_firmware.sh" \
        < "$FIRMWARE_DIR/LICENCE.iwlwifi_firmware"
fi

# --- not on the stick ------------------------------------------------------------
index tinycc "TinyCC" "0.9.28rc, commit $TCC_COMMIT" "LGPL 2.1" \
    "not on the stick: tcc.kapp, an app installed apart, carries TinyCC with its own notices" \
    "https://repo.or.cz/tinycc.git, commit $TCC_COMMIT (Kovalen-apps: tcc/fetch_tcc.sh)" \
    "/InstalledApps/tcc/licenses/COPYING.txt"

# Settings > About > Software reads the index whole (user/programs/settings/
# settingsapp.h: LICENCE_INDEX_MAX bytes, LICENCE_MAX entries; past them it
# says "more" rather than lose the end): the build keeps it within both, so
# every part is credited on the page (audit 17, L10).
index_bytes=$(wc -c < "$work/INDEX.txt")
index_entries=$(grep -c '^name:' "$work/INDEX.txt" || true)
if [ "$index_bytes" -gt 65536 ] || [ "$index_entries" -gt 64 ]; then
    echo "make_licenses.sh: INDEX.txt has $index_entries entries, $index_bytes bytes:" \
         "more than Settings shows (64, 64 KiB; raise LICENCE_MAX/LICENCE_INDEX_MAX)" >&2
    exit 1
fi

# All made: put them in place (a failed run leaves the old set whole).
for f in "$work"/*.txt; do
    cp "$f" "$OUT/$(basename "$f").new"
    mv -f "$OUT/$(basename "$f").new" "$OUT/$(basename "$f")"
done
# A text this run no longer makes (a part that left the stick) goes too, so
# the folder holds exactly what its index lists.
for f in "$OUT"/*.txt; do
    [ -e "$work/$(basename "$f")" ] || rm -f "$f"
done
