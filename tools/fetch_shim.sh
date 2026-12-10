#!/usr/bin/env bash
# =============================================================================
# fetch_shim.sh - download shim and MokManager, the first two links of
#                 Kovalen's Secure Boot chain (docs/SECURE_BOOT.md).
#
# WHAT THEY ARE
# A PC with Secure Boot on starts only a boot loader signed by a key in
# its firmware - on almost every PC, Microsoft's. Microsoft signs "shim"
# for Linux distributions: a tiny boot loader that starts ONE next program
# (named grubx64.efi), checked against the distribution's key or a key the
# machine's owner enrolled himself ("MOK", Machine Owner Key). MokManager
# (mmx64.efi) is the blue screen in which the owner enrolls that key.
# Kovalen ships both unchanged, from Debian's signed packages, and puts
# Limine, signed with the owner's key, where shim expects grubx64.efi.
#
# WHY A SCRIPT AND NOT A FILE IN GIT
# They are somebody else's signed binaries (about 2 MB). This script
# fetches the exact Debian packages Kovalen was tested with, checks each
# package AND each extracted file against the SHA-256 below (anything
# else is refused), and leaves shimx64.efi and mmx64.efi in shim/ (ignored
# by git), with Debian's copyright file for them (shim/copyright: shim's
# BSD-2-Clause licence, which the stick carries as /res/licenses/shim.txt,
# tools/make_licenses.sh). `make` runs it by itself the first time, like the Limine
# download.
#
# WHICH VERSION, AND SBAT
#   shim 16.1 (Debian source package shim 16.1-2), from
#     shim-signed 1.51+16.1-2               shimx64.efi.signed: signed by
#                                           Microsoft UEFI CA 2011 AND 2023
#     shim-helpers-amd64-signed 1+16.1+2    mmx64.efi.signed: signed by
#                                           Debian's key, which shim trusts
#   shim's SBAT line is "shim,4" (Debian: "shim.debian,1"). SBAT is how
#   broken boot loaders are revoked: the firmware variable SbatLevel names
#   the lowest generation of each component that may still run, and shim
#   refuses anything older - itself included. shim 16.1 is generation 4,
#   the newest its own built-in revocation list knows (.sbatlevel
#   2025051000: shim,4 grub,5); a newer shim must replace it the day a
#   later SbatLevel revokes generation 4 (PLAN.md K130). shim may
#   raise SbatLevel itself (that is shim, not Kovalen, writing it; it only
#   concerns shim and GRUB, never Windows). Limine gets an SBAT section of
#   its own at build time (tools/secureboot/pack_iso.sh), which shim needs
#   to start it.
# fbx64.efi (shim's "fallback", which writes boot entries into the
# firmware) is deliberately NOT taken: without it shim goes straight to
# grubx64.efi, and nothing on the stick writes firmware variables except
# MokManager when the owner enrolls a key.
#
# Usage: tools/fetch_shim.sh                (from the repository's top)
#        SHIM_DIR=somewhere tools/fetch_shim.sh
#        DEBIAN_MIRROR=<a mirror's URL, ending in /debian> ...
# =============================================================================
set -euo pipefail

SHIM_DIR="${SHIM_DIR:-shim}"
MIRROR="${DEBIAN_MIRROR:-https://deb.debian.org/debian}"
# Packages leave the mirrors when newer ones arrive; snapshot.debian.org
# keeps every one forever, so it is the second place to look.
SNAPSHOT="https://snapshot.debian.org/archive/debian"

# package file (pool path)  snapshot time  sha-256 of the .deb
PACKAGES=(
  "pool/main/s/shim-signed/shim-signed_1.51+16.1-2_amd64.deb 20260622T023321Z 993868c31cca3eab054a0c51c124a4a8b3904f49fb002feb4b09cb9415200e74"
  "pool/main/s/shim-helpers-amd64-signed/shim-helpers-amd64-signed_1+16.1+2_amd64.deb 20260403T203237Z 6a6d340710ffc067198af33785d1e04836b2cc0d259ec4b080a06604d333a8cb"
)
# file in the package             name here    sha-256
FILES=(
  "usr/lib/shim/shimx64.efi.signed shimx64.efi 637d7916c0b0b9cb505612f39e8c47b47894957f15a1e711b22a2ae5bbec286d"
  "usr/lib/shim/mmx64.efi.signed   mmx64.efi   3480a42892865d356a15759cb2271bfeb009d5687c153896d3983c354cd2d949"
  "usr/share/doc/shim-signed/copyright copyright 9a121b9d67f67de8465483f83614f80d20b24b25eb261eda5b142e54f53a2f82"
)

for tool in curl ar tar; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "fetch_shim: $tool is needed" >&2
        exit 2
    fi
done
if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

all_here=1
for entry in "${FILES[@]}"; do
    read -r _ name expected <<<"$entry"
    if [ ! -f "$SHIM_DIR/$name" ] || [ "$(sha256 "$SHIM_DIR/$name")" != "$expected" ]; then
        all_here=0
    fi
done
if [ "$all_here" = 1 ]; then
    echo "  ok    shim and MokManager already in $SHIM_DIR/"
    exit 0
fi

mkdir -p "$SHIM_DIR"
work="$(mktemp -d "${TMPDIR:-/tmp}/kovalen-shim.XXXXXX")"
trap 'rm -rf "$work"' EXIT

for entry in "${PACKAGES[@]}"; do
    read -r path stamp expected <<<"$entry"
    name="$(basename "$path")"
    deb="$work/$name"
    if ! curl -fsSL --retry 2 --max-time 300 -o "$deb" "$MIRROR/$path" &&
       ! curl -fsSL --retry 2 --max-time 300 -o "$deb" "$SNAPSHOT/$stamp/$path"; then
        echo "  FAIL  $name: download failed ($MIRROR/$path, and snapshot.debian.org)" >&2
        exit 1
    fi
    actual="$(sha256 "$deb")"
    if [ "$actual" != "$expected" ]; then
        echo "  FAIL  $name: SHA-256 is $actual, expected $expected - not used" >&2
        exit 1
    fi
    echo "  ok    $name (SHA-256 checked)"
    # A .deb is an `ar` archive holding data.tar.* with the files.
    mkdir -p "$work/x" "$work/ar-$name"
    (cd "$work/ar-$name" && ar x "$deb")
    data="$(ls "$work/ar-$name"/data.tar.* 2>/dev/null | head -n 1)"
    if [ -z "$data" ]; then
        echo "  FAIL  $name: no data.tar inside" >&2
        exit 1
    fi
    tar -xf "$data" -C "$work/x"
done

for entry in "${FILES[@]}"; do
    read -r path name expected <<<"$entry"
    if [ ! -f "$work/x/$path" ]; then
        echo "  FAIL  $name: $path is not in the package" >&2
        exit 1
    fi
    actual="$(sha256 "$work/x/$path")"
    if [ "$actual" != "$expected" ]; then
        echo "  FAIL  $name: SHA-256 is $actual, expected $expected - not used" >&2
        exit 1
    fi
    cp "$work/x/$path" "$SHIM_DIR/$name.part"
    mv -f "$SHIM_DIR/$name.part" "$SHIM_DIR/$name"
    echo "  ok    $name ($(wc -c <"$SHIM_DIR/$name") bytes, SHA-256 checked)"
done
echo "shim 16.1 (Debian) and MokManager are in $SHIM_DIR/."
