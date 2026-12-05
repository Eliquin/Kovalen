#!/usr/bin/env bash
# =============================================================================
# secureboot-test.sh - the Secure Boot chain, end to end, in QEMU.
#
#   tests/secureboot-test.sh build/iso_root-kovalen     (make test-secureboot)
#
# Takes the staged files of kovalen.iso and makes several sticks from them,
# each booted from a virtual USB stick on OVMF (QEMU's UEFI firmware) built
# with Secure Boot, with Microsoft's keys enrolled - like a PC as it leaves
# the factory:
#
#   signed       Limine signed with a throwaway key made here       must boot,
#                                                                   "Verified boot: yes"
#   kernel       the signed stick, one byte of kernel.elf changed   refused by Limine
#   module       ... one byte of /boot/bin/desktop changed          refused by Limine
#   config       ... one character of limine.conf changed           refused by Limine
#   unsigned     Limine not signed (a build without a key)          refused by shim
#   sb-off       the signed stick, Secure Boot off                  boots, hashes checked
#   unsigned-off the unsigned stick, Secure Boot off                boots, as before S9
#
# The changed sticks are made from the signed one without signing again,
# as another system would change a stick (pack_iso.sh PACK_REUSE=1).
#
# HOW THE TEST KEY IS TRUSTED. On the laptop the owner enrolls his key
# once at the blue MokManager screen, which stores it in shim's MokList
# variable. Here the test certificate is written into MokList of the VARS
# file before booting (virt-fw-vars --add-mok), exactly what MokManager
# would have stored: the firmware still trusts only Microsoft, and shim
# trusts the key through MokList, as on the laptop. Nothing is put into db.
#
# Needs: qemu-system-x86_64, OVMF with Secure Boot (Debian/Ubuntu package
# `ovmf`: OVMF_CODE_4M.secboot.fd, OVMF_VARS_4M.ms.fd), openssl, sbsigntool,
# mtools, xorriso, and virt-fw-vars (package python3-virt-firmware; if it
# is missing, virt-firmware is installed with pip into build/).
# Paths can be changed with OVMF_CODE_SECBOOT, OVMF_VARS_MS, OVMF_CODE,
# OVMF_VARS. SB_TIMEOUT (seconds per boot, default 240). SB_SKIP_MISSING=1
# (as `make test` runs it): a missing tool is a loud SKIP, not a failure.
# =============================================================================
set -u

SRC="${1:?usage: secureboot-test.sh STAGED_ISO_FOLDER}"
W="build/secureboot-test"
OVMF_CODE_SECBOOT="${OVMF_CODE_SECBOOT:-/usr/share/OVMF/OVMF_CODE_4M.secboot.fd}"
OVMF_VARS_MS="${OVMF_VARS_MS:-/usr/share/OVMF/OVMF_VARS_4M.ms.fd}"
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"
TIMEOUT="${SB_TIMEOUT:-240}"
SHIM_LOCK_GUID="605dab50-e046-4300-abb6-3dd810dd8b23"
VIRT_FIRMWARE_VERSION="26.10"
export MTOOLS_SKIP_CHECK=1

missing=""
for tool in qemu-system-x86_64 openssl sbsign mcopy xorriso b2sum; do
    command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
done
for f in "$OVMF_CODE_SECBOOT" "$OVMF_VARS_MS" "$OVMF_CODE" "$OVMF_VARS"; do
    [ -f "$f" ] || missing="$missing $f"
done
skip_or_fail() {
    if [ "${SB_SKIP_MISSING:-0}" = 1 ]; then
        echo "==> SECURE BOOT TEST SKIPPED: $1"
        echo "    (install the tools and run make test-secureboot)"
        exit 0
    fi
    echo "error: $1" >&2
    exit 2
}
if [ -n "$missing" ] && [ "${SB_SKIP_MISSING:-0}" = 1 ]; then
    skip_or_fail "missing:$missing"
fi
if [ -n "$missing" ]; then
    echo "error: missing:$missing" >&2
    echo "  (Debian/Ubuntu: sudo apt install qemu-system-x86 ovmf sbsigntool mtools xorriso)" >&2
    exit 2
fi
[ -d "$SRC/boot/limine" ] || { echo "error: $SRC is not a staged ISO folder (make kovalen.iso)" >&2; exit 2; }

rm -rf "$W"
mkdir -p "$W"

# --- virt-fw-vars --------------------------------------------------------------
VIRT_FW_VARS="$(command -v virt-fw-vars || true)"
if [ -z "$VIRT_FW_VARS" ]; then
    VENV="build/virt-firmware-venv"
    if [ ! -x "$VENV/bin/virt-fw-vars" ]; then
        echo "note: virt-fw-vars not found; installing virt-firmware $VIRT_FIRMWARE_VERSION into $VENV"
        python3 -m venv "$VENV" >/dev/null &&
            "$VENV/bin/pip" install -q "virt-firmware==$VIRT_FIRMWARE_VERSION" >/dev/null 2>&1 || {
            skip_or_fail "could not install virt-firmware (apt install python3-virt-firmware)"
        }
    fi
    VIRT_FW_VARS="$VENV/bin/virt-fw-vars"
fi

# --- a throwaway key, and VARS that trust it through shim's MokList -------------
openssl req -new -x509 -newkey rsa:2048 -nodes -sha256 -days 30 \
    -subj "/CN=Kovalen Secure Boot test key (throwaway)/" \
    -addext "extendedKeyUsage=codeSigning" \
    -keyout "$W/test.key" -out "$W/test.crt" 2>/dev/null || { echo "error: openssl failed" >&2; exit 2; }
openssl x509 -in "$W/test.crt" -outform DER -out "$W/test.cer"
"$VIRT_FW_VARS" -i "$OVMF_VARS_MS" -o "$W/vars-mok.fd" \
    --add-mok "$SHIM_LOCK_GUID" "$W/test.cer" >"$W/virt-fw-vars.log" 2>&1 ||
    { cat "$W/virt-fw-vars.log"; echo "error: virt-fw-vars failed" >&2; exit 2; }
if ! "$VIRT_FW_VARS" -i "$W/vars-mok.fd" -p 2>/dev/null | grep -q "^MokList"; then
    echo "error: the test VARS have no MokList" >&2
    exit 2
fi

# --- the sticks -------------------------------------------------------------------
pack() {    # pack <folder> <iso> [key cert]
    LIMINE_DIR=limine SHIM_DIR=shim PACK_QUIET=1 KOVALEN_SIGNING_KEY="${3:-}" \
        KOVALEN_SIGNING_CERT="${4:-}" tools/secureboot/pack_iso.sh "$1" "$2"
}
repack() {  # repack <folder> <iso>: the ISO again, the boot loaders untouched
    LIMINE_DIR=limine SHIM_DIR=shim PACK_REUSE=1 tools/secureboot/pack_iso.sh "$1" "$2"
}
flip_byte() {   # flip_byte <file> <offset>
    local old
    old=$(od -An -tu1 -j "$2" -N1 "$1" | tr -d ' ')
    printf "$(printf '\\%03o' $(( (old + 1) & 255 )))" |
        dd of="$1" bs=1 seek="$2" conv=notrunc status=none
}

echo "==> making the test sticks"
cp -a "$SRC" "$W/signed"
pack "$W/signed" "$W/signed.iso" "$W/test.key" "$W/test.crt" >/dev/null || exit 1
cp -a "$SRC" "$W/unsigned"
pack "$W/unsigned" "$W/unsigned.iso" || exit 1

cp -a "$W/signed" "$W/kernel"
flip_byte "$W/kernel/boot/kernel.elf" 4096
repack "$W/kernel" "$W/kernel.iso" || exit 1

cp -a "$W/signed" "$W/module"
flip_byte "$W/module/boot/bin/desktop" 200
repack "$W/module" "$W/module.iso" || exit 1

cp -a "$W/signed" "$W/config"
sed -i 's/^timeout: 3$/timeout: 5/' "$W/config/boot/limine/limine.conf"
cmp -s "$W/signed/boot/limine/limine.conf" "$W/config/boot/limine/limine.conf" &&
    { echo "error: the config was not changed (no 'timeout: 3' line?)" >&2; exit 1; }
repack "$W/config" "$W/config.iso" || exit 1

# The signed boot loader really is signed, and the unsigned one is not.
sbverify --cert "$W/test.crt" "$W/signed/EFI/BOOT/grubx64.efi" >/dev/null 2>&1 ||
    { echo "error: the signed stick's grubx64.efi does not verify" >&2; exit 1; }
if sbverify --list "$W/unsigned/EFI/BOOT/grubx64.efi" 2>/dev/null | grep -q "signature 1"; then
    echo "error: the unsigned stick's grubx64.efi carries a signature" >&2
    exit 1
fi

# --- booting ------------------------------------------------------------------------
# boot <name> <iso> <secboot: 1/0> <vars>: QEMU in the background; the
# serial log (OVMF and Limine print there too) goes to $W/<name>.log.
boot() {
    local name="$1" iso="$2" secure="$3" vars="$4" code
    if [ "$secure" = 1 ]; then code="$OVMF_CODE_SECBOOT"; else code="$OVMF_CODE"; fi
    cp "$vars" "$W/$name.vars"
    timeout "$TIMEOUT" qemu-system-x86_64 \
        -machine q35,smm=on -global driver=cfi.pflash01,property=secure,value=on \
        -drive "if=pflash,format=raw,unit=0,readonly=on,file=$code" \
        -drive "if=pflash,format=raw,unit=1,file=$W/$name.vars" \
        -m 512M -smp 1 \
        -drive "file=$iso,format=raw,if=none,id=stick,snapshot=on" \
        -device qemu-xhci -device usb-storage,drive=stick,bootindex=0 \
        -display none -serial "file:$W/$name.log" -monitor none -no-reboot \
        >"$W/$name.qemu.log" 2>&1 &
    echo $! > "$W/$name.pid"
}

# The log without the firmware's screen-drawing escape codes.
text() { sed 's/\x1b\[[0-9;=?]*[a-zA-Z]//g' "$W/$1.log" 2>/dev/null | tr -s ' \r' ' '; }

# wait_for <name> <regex that ends the boot>: until it shows up, QEMU ends,
# or the time is up. Then QEMU is stopped.
wait_for() {
    local name="$1" pattern="$2" pid
    pid=$(cat "$W/$name.pid")
    local waited=0
    while kill -0 "$pid" 2>/dev/null && [ "$waited" -lt "$TIMEOUT" ]; do
        if text "$name" | grep -aEq "$pattern"; then
            sleep 2         # a little more of the log
            break
        fi
        sleep 2
        waited=$((waited + 2))
    done
    kill "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    text "$name" > "$W/$name.txt"
}

FAILED=0
pass() { echo "    PASS  $1"; }
fail() { echo "    FAIL  $1" >&2; FAILED=1; }
started() { grep -aq "Kovalen kernel started" "$W/$1.txt"; }

# expect_boot <name> <kernel line that must be there>...
expect_boot() {
    local name="$1"; shift
    if ! started "$name"; then
        fail "$name: the kernel did not start"
        tail -c 1500 "$W/$name.txt" | sed 's/^/          /' >&2
        return
    fi
    local ok=1
    for line in "$@"; do
        if ! grep -aq "$line" "$W/$name.txt"; then
            fail "$name: no '$line' in the kernel log"
            ok=0
        fi
    done
    [ "$ok" = 1 ] && pass "$name: booted; $(grep -ao 'Verified boot: [a-zA-Z]*' "$W/$name.txt" | head -n 1)"
    grep -aE "Secure Boot:|Boot files:|Verified boot:" "$W/$name.txt" | sed 's/^/          /'
}

# expect_refused <name> <regex of the refusal message> <who refuses>
expect_refused() {
    local name="$1" pattern="$2" who="$3"
    if started "$name"; then
        fail "$name: the kernel STARTED - the change was not noticed"
        return
    fi
    local message
    message=$(grep -aoE "$pattern" "$W/$name.txt" | head -n 1)
    if [ -n "$message" ]; then
        pass "$name: refused by $who: \"$message\""
    else
        fail "$name: the kernel did not start, but $who's refusal was not seen"
        tail -c 800 "$W/$name.txt" | sed 's/^/          /' >&2
    fi
}

KERNEL_DONE="Verified boot: |PANIC|Kernel panic"
LIMINE_REFUSAL="Blake2b hash for URI [^ ]* does not match|CHECKSUM MISMATCH FOR CONFIG FILE"
SHIM_REFUSAL="Verification failed: \([^)]*\) Security Violation|Security Violation|Access Denied"

echo "==> booting with Secure Boot on (OVMF with Microsoft's keys; the test key in MokList)"
boot signed "$W/signed.iso" 1 "$W/vars-mok.fd"
boot kernel "$W/kernel.iso" 1 "$W/vars-mok.fd"
boot module "$W/module.iso" 1 "$W/vars-mok.fd"
boot config "$W/config.iso" 1 "$W/vars-mok.fd"
wait_for signed "$KERNEL_DONE"
wait_for kernel "$LIMINE_REFUSAL|$KERNEL_DONE"
wait_for module "$LIMINE_REFUSAL|$KERNEL_DONE"
wait_for config "$LIMINE_REFUSAL|$KERNEL_DONE"
boot unsigned "$W/unsigned.iso" 1 "$W/vars-mok.fd"
echo "==> booting with Secure Boot off"
boot sb-off "$W/signed.iso" 0 "$OVMF_VARS"
boot unsigned-off "$W/unsigned.iso" 0 "$OVMF_VARS"
wait_for unsigned "$SHIM_REFUSAL|$KERNEL_DONE"
wait_for sb-off "$KERNEL_DONE"
wait_for unsigned-off "$KERNEL_DONE"

echo "==> results"
expect_boot signed "Secure Boot: on" "Boot files: [0-9]* checked against their BLAKE2B hashes, all match" \
    "Verified boot: yes"
expect_refused kernel "$LIMINE_REFUSAL" "Limine"
expect_refused module "$LIMINE_REFUSAL" "Limine"
expect_refused config "$LIMINE_REFUSAL" "Limine"
expect_refused unsigned "$SHIM_REFUSAL" "shim"
expect_boot sb-off "Secure Boot: off" "all match" "Verified boot: partly"
expect_boot unsigned-off "Secure Boot: off" "all match" "Verified boot: partly"

if [ "$FAILED" = 0 ]; then
    echo "==> SECURE BOOT TESTS PASSED"
    exit 0
fi
echo "==> SECURE BOOT TESTS FAILED (logs in $W/)" >&2
exit 1
