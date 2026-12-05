#!/usr/bin/env bash
# =============================================================================
# fetch_firmware.sh - download the Wi-Fi firmware Kovalen may put on its ISO.
#
# WHY A SCRIPT AND NOT A FILE IN GIT
# An Intel Wi-Fi card is a small computer of its own: before it does
# anything it must be given its program, the "firmware" (or "microcode",
# a .ucode file). Intel lets everyone redistribute that file unchanged
# (see LICENCE.iwlwifi_firmware), and Linux distributions ship it in the
# "linux-firmware" collection. It is 1.4 MB of somebody else's binary, so
# it is not committed here: this script fetches the exact files Kovalen
# was written against, checks each one against its SHA-256 below (a
# changed or damaged file is refused), and puts them in firmware/ (ignored
# by git). `make` then copies whatever is there onto the ISO, next to the
# licence; without the folder the ISO is built as before, and the Wi-Fi
# driver reports "firmware missing".
#
# WHICH FILES
# The AX201 (and the other "Qu" family CNVi cards: AX201, AX101, AX203,
# Wireless-AC 9462/9560 in Qu chipsets) has one firmware per MAC chip
# revision and radio, named iwlwifi-<mac>-<step>-<radio>-<step>-<api>.ucode.
# The driver reads the revision registers and picks one of:
#   iwlwifi-QuZ-a0-hr-b0-77.ucode   Comet Lake (CML-H, the Legion 5's 0x06F0)
#   iwlwifi-Qu-b0-hr-b0-77.ucode    Ice Lake / Qu B-step
#   iwlwifi-Qu-c0-hr-b0-77.ucode    Qu C-step (Tiger Lake, Jasper Lake ...)
# 77 is the firmware interface ("API") version: the last one Intel made
# for this family, and the one Linux requires today.
#
# Usage: tools/fetch_firmware.sh            (from the repository's top)
#        FIRMWARE_DIR=somewhere tools/fetch_firmware.sh
#        LINUX_FIRMWARE_URL=<a mirror's raw-file URL prefix> ...
# =============================================================================
set -euo pipefail

FIRMWARE_DIR="${FIRMWARE_DIR:-firmware}"
# A fixed tag of linux-firmware: the same bytes for everyone. The SHA-256
# sums are what really pins the files; the tag just finds them.
TAG="20261124"
BASE="${LINUX_FIRMWARE_URL:-https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain}"

# path in linux-firmware              sha-256
FILES=(
  "intel/iwlwifi/iwlwifi-QuZ-a0-hr-b0-77.ucode 8f1b9bb98739a402d8414b7855b2c42256550ede329d06947d0f431f538dde77"
  "intel/iwlwifi/iwlwifi-Qu-b0-hr-b0-77.ucode  5e53c77a19f0cfabe039541bad814f90f47a6fec75ca6e3274610167c25897de"
  "intel/iwlwifi/iwlwifi-Qu-c0-hr-b0-77.ucode  71bfd1f64299dcc32a6b3ff068a3b7c189f56a78d9d90add4b79cd463506700e"
  "LICENSES/LICENCE.iwlwifi_firmware          16d5040c7cf851fc693b7542e20870935b99802533ea1bfd231c377a2305e5c5"
)

if ! command -v curl >/dev/null 2>&1; then
    echo "fetch_firmware: curl is needed" >&2
    exit 2
fi
if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

mkdir -p "$FIRMWARE_DIR"
failed=0
for entry in "${FILES[@]}"; do
    read -r path expected <<<"$entry"
    name="$(basename "$path")"
    target="$FIRMWARE_DIR/$name"
    if [ -f "$target" ] && [ "$(sha256 "$target")" = "$expected" ]; then
        echo "  ok    $name (already here)"
        continue
    fi
    tmp="$target.part"
    if ! curl -fsSL --retry 2 --max-time 300 -o "$tmp" "$BASE/$path?h=$TAG"; then
        echo "  FAIL  $name: download failed ($BASE/$path)" >&2
        rm -f "$tmp"
        failed=1
        continue
    fi
    actual="$(sha256 "$tmp")"
    if [ "$actual" != "$expected" ]; then
        echo "  FAIL  $name: SHA-256 is $actual, expected $expected - not used" >&2
        rm -f "$tmp"
        failed=1
        continue
    fi
    mv -f "$tmp" "$target"
    echo "  ok    $name ($(wc -c <"$target") bytes, SHA-256 checked)"
done

if [ "$failed" != 0 ]; then
    echo "fetch_firmware: some files are missing; the ISO is built without them" >&2
    exit 1
fi
echo "Firmware is in $FIRMWARE_DIR/; 'make' puts it on the ISO (/boot/firmware)."
