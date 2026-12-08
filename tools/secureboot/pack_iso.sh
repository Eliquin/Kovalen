#!/usr/bin/env bash
# =============================================================================
# pack_iso.sh - turn a staged ISO folder into Kovalen's bootable image, with
#               the Secure Boot chain (docs/SECURE_BOOT.md, PLAN.md S9).
#
#   tools/secureboot/pack_iso.sh <staged folder> <output .iso>
#
# The folder already holds the kernel, the modules, /boot/limine/hashes.b2
# and /boot/limine/limine.conf with a BLAKE2B hash after every file
# (GNUmakefile, make_conf). This script adds the boot loaders:
#
#   1. Limine's EFI program gets an .sbat section (shim refuses a program
#      without one) - added with objcopy after Limine's last section.
#   2. The BLAKE2B hash of limine.conf is written INTO that program
#      (`limine enroll-config`): Limine then refuses a changed config, and
#      also stops offering its editor unless the config allows it.
#   3. If a signing key is given (KOVALEN_SIGNING_KEY, KOVALEN_SIGNING_CERT:
#      PEM files, see tools/secureboot/make_signing_key.sh), the program is
#      signed with it (sbsign). Without one it stays unsigned and this says
#      so: it then boots only with Secure Boot off. Signing comes LAST: any
#      change after it would break the signature.
#   4. The UEFI boot files go into /EFI/BOOT, both in the ISO's file tree
#      and in the FAT image the firmware boots from (El Torito, and the
#      EFI partition when the ISO is written to a stick):
#        BOOTX64.EFI   shim, signed by Microsoft (tools/fetch_shim.sh)
#        grubx64.efi   Limine, under the name shim starts
#        mmx64.efi     MokManager, for enrolling the owner's key
#        /KOVALEN.CER  the owner's certificate, for MokManager (if signed)
#   5. xorriso makes the hybrid ISO (BIOS and UEFI, CD and stick, with a
#      GPT that leaves room for more partitions) and `limine bios-install`
#      makes it bootable by a BIOS from a stick.
#
# Environment: LIMINE_DIR (default limine), SHIM_DIR (default shim),
#   KOVALEN_SIGNING_KEY, KOVALEN_SIGNING_CERT (optional, together),
#   PACK_QUIET=1 (no "not signed" note; for test images),
#   PACK_UNSIGNED_WHY=development (a key exists, but this stick is left
#   unsigned on purpose: the note says so - GNUmakefile, K131).
# Needs: objcopy, objdump, b2sum, mtools (mformat, mmd, mcopy), xorriso,
#   and for signing sbsign/sbverify (package sbsigntool) and openssl.
# =============================================================================
set -euo pipefail

ROOT="${1:?usage: pack_iso.sh STAGED_FOLDER OUTPUT.iso}"
OUT="${2:?usage: pack_iso.sh STAGED_FOLDER OUTPUT.iso}"
LIMINE_DIR="${LIMINE_DIR:-limine}"
SHIM_DIR="${SHIM_DIR:-shim}"
KEY="${KOVALEN_SIGNING_KEY:-}"
CERT="${KOVALEN_SIGNING_CERT:-}"
CONF="$ROOT/boot/limine/limine.conf"
export MTOOLS_SKIP_CHECK=1

fail() { echo "pack_iso: $*" >&2; exit 1; }

[ -f "$CONF" ] || fail "$CONF is missing"
for f in "$LIMINE_DIR/BOOTX64.EFI" "$LIMINE_DIR/limine" "$SHIM_DIR/shimx64.efi" "$SHIM_DIR/mmx64.efi"; do
    [ -f "$f" ] || fail "$f is missing (make downloads it; or run tools/fetch_shim.sh)"
done
for tool in objcopy objdump b2sum mformat mmd mcopy xorriso; do
    command -v "$tool" >/dev/null 2>&1 || fail "$tool is needed"
done
if [ -n "$KEY" ] || [ -n "$CERT" ]; then
    [ -n "$KEY" ] && [ -n "$CERT" ] || fail "give both KOVALEN_SIGNING_KEY and KOVALEN_SIGNING_CERT"
    [ -r "$KEY" ] || fail "the signing key $KEY can't be read"
    [ -r "$CERT" ] || fail "the certificate $CERT can't be read"
    for tool in sbsign sbverify openssl; do
        command -v "$tool" >/dev/null 2>&1 || fail "$tool is needed to sign (apt install sbsigntool openssl)"
    done
fi

WORK="$OUT.work"
# PACK_REUSE=1: the folder was packed before; only make the ISO again from
# it, touching nothing (tests/secureboot-test.sh: a stick changed later,
# as by another system, keeps the old signed boot loader).
if [ "${PACK_REUSE:-0}" = 1 ]; then
    [ -f "$ROOT/boot/limine/efiboot.img" ] || fail "PACK_REUSE: $ROOT was never packed"
    mkdir -p "$WORK"
    SKIP_TO_ISO=1
fi
if [ "${SKIP_TO_ISO:-0}" != 1 ]; then
rm -rf "$WORK"
mkdir -p "$WORK"

# --- 1. SBAT -----------------------------------------------------------------
# shim (15.3 and later) checks a program's SBAT data against the firmware's
# revocation list and refuses a program that has none. Limine's release
# binary has none, so we add the section: the standard "sbat" line, then
# Limine's own generation (1: nothing of Limine was ever revoked).
version="$("$LIMINE_DIR/limine" --version | head -n 1 | awk '{print $2}')"
[ -n "$version" ] || fail "can't read Limine's version"
cat > "$WORK/sbat.csv" <<EOF
sbat,1,SBAT Version,sbat,1,https://github.com/rhboot/shim/blob/main/SBAT.md
limine,1,Limine,limine,$version,https://github.com/limine-bootloader/limine
EOF
if objdump -h "$LIMINE_DIR/BOOTX64.EFI" | awk '{print $2}' | grep -qx '.sbat'; then
    cp "$LIMINE_DIR/BOOTX64.EFI" "$WORK/limine.efi"     # a Limine that brings its own
else
    # The new section goes right after the last one, at the next multiple
    # of the section alignment (PE images map sections in address order).
    end=0
    while read -r size vma_hex; do
        e=$(( 16#$vma_hex + 16#$size ))
        [ "$e" -gt "$end" ] && end=$e
    done < <(objdump -h "$LIMINE_DIR/BOOTX64.EFI" | awk '$1 ~ /^[0-9]+$/ { print $3, $4 }')
    align_hex="$(objdump -p "$LIMINE_DIR/BOOTX64.EFI" | awk '/^SectionAlignment/ { print $2 }')"
    [ "$end" -gt 0 ] && [ -n "$align_hex" ] || fail "can't read Limine's sections"
    align=$(( 16#$align_hex ))
    [ "$align" -gt 0 ] || fail "can't read Limine's section alignment"
    vma=$(( (end + align - 1) / align * align ))
    objcopy --add-section .sbat="$WORK/sbat.csv" \
            --set-section-flags .sbat=contents,alloc,load,readonly,data \
            --change-section-vma .sbat="$vma" \
            "$LIMINE_DIR/BOOTX64.EFI" "$WORK/limine.efi"
fi

# --- 1b. a note for Rufus ------------------------------------------------------
# shim only ever starts \EFI\BOOT\grubx64.efi, so that is Limine's name on the
# stick. Rufus (the usual Windows tool for making sticks) then takes it for
# GRUB and offers "ISO mode" (files copied to a FAT32 stick, GPT or MBR) only
# if it finds GRUB's FAT driver in it, recognised by the text "fshelp" and a
# file system's name. Without it Rufus forces DD mode (the image as it is).
# Limine reads FAT32 itself, so the same text is added as a small data
# section of its own, before signing - Limine never reads it.
printf 'fshelp\0fat\0' > "$WORK/rufus.bin"
end=0
while read -r size vma_hex; do
    e=$(( 16#$vma_hex + 16#$size ))
    [ "$e" -gt "$end" ] && end=$e
done < <(objdump -h "$WORK/limine.efi" | awk '$1 ~ /^[0-9]+$/ { print $3, $4 }')
align=$(( 16#$(objdump -p "$WORK/limine.efi" | awk '/^SectionAlignment/ { print $2 }') ))
[ "$end" -gt 0 ] && [ "$align" -gt 0 ] || fail "can't read Limine's sections"
objcopy --add-section .fsnote="$WORK/rufus.bin" \
        --set-section-flags .fsnote=contents,alloc,load,readonly,data \
        --change-section-vma .fsnote="$(( (end + align - 1) / align * align ))" \
        "$WORK/limine.efi" "$WORK/limine-noted.efi"
mv "$WORK/limine-noted.efi" "$WORK/limine.efi"

# --- 2. enroll the config's hash -----------------------------------------------
conf_hash="$(b2sum "$CONF" | cut -d' ' -f1)"
"$LIMINE_DIR/limine" enroll-config --quiet "$WORK/limine.efi" "$conf_hash" ||
    fail "limine enroll-config failed"

# --- 3. sign -------------------------------------------------------------------
if [ -n "$KEY" ]; then
    sbsign --key "$KEY" --cert "$CERT" --output "$WORK/grubx64.efi" "$WORK/limine.efi" \
        >/dev/null 2>"$WORK/sbsign.log" || { cat "$WORK/sbsign.log" >&2; fail "sbsign failed"; }
    sbverify --cert "$CERT" "$WORK/grubx64.efi" >/dev/null 2>&1 ||
        fail "the signature just made does not verify with $CERT"
    openssl x509 -in "$CERT" -outform DER -out "$WORK/KOVALEN.CER" 2>/dev/null ||
        openssl x509 -in "$CERT" -inform DER -outform DER -out "$WORK/KOVALEN.CER" ||
        fail "can't convert $CERT for MokManager"
    echo "  SIGN $(basename "$OUT"): boot loader signed with $(basename "$CERT")"
else
    cp "$WORK/limine.efi" "$WORK/grubx64.efi"
    if [ "${PACK_QUIET:-0}" != 1 ] && [ "${PACK_UNSIGNED_WHY:-}" = development ]; then
        echo "  NOTE $(basename "$OUT"): NOT SIGNED - a development stick is never signed with the"
        echo "       owner's key (PLAN.md K131): with Secure Boot on, only release sticks start."
        echo "       It boots with Secure Boot OFF. make SIGN_DEVELOPMENT=1 signs it anyway."
    elif [ "${PACK_QUIET:-0}" != 1 ]; then
        echo "  NOTE $(basename "$OUT"): NOT SIGNED - no KOVALEN_SIGNING_KEY/KOVALEN_SIGNING_CERT."
        echo "       It boots with Secure Boot OFF (files still hash-checked); with Secure Boot"
        echo "       on, shim refuses it. See docs/SECURE_BOOT.md."
    fi
fi

# --- 4. the UEFI boot files ------------------------------------------------------
mkdir -p "$ROOT/EFI/BOOT"
rm -f "$ROOT/EFI/BOOT/"* "$ROOT/boot/limine/limine-uefi-cd.bin" "$ROOT/KOVALEN.CER"
cp "$SHIM_DIR/shimx64.efi" "$ROOT/EFI/BOOT/BOOTX64.EFI"
cp "$WORK/grubx64.efi" "$ROOT/EFI/BOOT/grubx64.efi"
cp "$SHIM_DIR/mmx64.efi" "$ROOT/EFI/BOOT/mmx64.efi"
if [ -f "$WORK/KOVALEN.CER" ]; then cp "$WORK/KOVALEN.CER" "$ROOT/KOVALEN.CER"; fi

IMG="$ROOT/boot/limine/efiboot.img"
rm -f "$IMG"
truncate -s 4M "$IMG"
mformat -i "$IMG" -v KOVALEN ::
mmd -i "$IMG" ::/EFI ::/EFI/BOOT
mcopy -i "$IMG" "$ROOT/EFI/BOOT/BOOTX64.EFI" "$ROOT/EFI/BOOT/grubx64.efi" \
      "$ROOT/EFI/BOOT/mmx64.efi" ::/EFI/BOOT/
if [ -f "$ROOT/KOVALEN.CER" ]; then mcopy -i "$IMG" "$ROOT/KOVALEN.CER" ::/KOVALEN.CER; fi
fi

# --- 5. the ISO --------------------------------------------------------------------
# The image carries a GPT, so that Kovalen can add a partition for its own
# data after the boot partitions on a stick written from it (PLAN.md,
# "After Stage F", item 1). xorriso writes one when the EFI image is also
# a partition (-efi-boot-part --efi-boot-image) and there is no Mac HFS+
# part: three entries - "Gap0" (the El Torito boot image area), the EFI
# system partition (efiboot.img, which UEFI firmware boots from on a
# stick) and "Gap1" (the rest of the ISO) - behind a protective MBR.
# A CD/DVD drive reads the same image through El Torito, as before.
xorriso -as mkisofs -R -r -J \
    -b boot/limine/limine-bios-cd.bin \
    -no-emul-boot -boot-load-size 4 -boot-info-table \
    --efi-boot boot/limine/efiboot.img \
    -efi-boot-part --efi-boot-image --protective-msdos-label \
    "$ROOT" -o "$OUT" 2>"$WORK/xorriso.log" || { cat "$WORK/xorriso.log" >&2; fail "xorriso failed"; }
# BIOS boot from a stick: Limine's first stage goes into the protective
# MBR's boot code, its second into the room it makes by shrinking the
# GPT's entry arrays (to 52 entries - plenty). Without
# --no-gpt-to-mbr-isohybrid-conversion Limine would turn the GPT back
# into an MBR "for compatibility", with no free slot left after it.
"$LIMINE_DIR/limine" bios-install --no-gpt-to-mbr-isohybrid-conversion "$OUT" \
    >"$WORK/bios-install.log" 2>&1 || { cat "$WORK/bios-install.log" >&2; fail "limine bios-install failed"; }
rm -rf "$WORK"
