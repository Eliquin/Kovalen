#!/usr/bin/env bash
# =============================================================================
# gpt-stick-test.sh - a stick written from Kovalen's ISO gets a partition
# after its boot partitions, and still starts (PLAN.md, "After Stage F",
# item 1).
#
#   tests/gpt-stick-test.sh      (make test-gpt-stick; after `make kovalen.iso`)
#
# The development stick (build/iso_root-kovalen), packed again with
# "console usbdisk=rw" on its first entry, is written to the start of a
# 2 GiB stick image as dd writes it: its GPT's backup is then at the end
# of the IMAGE, not of the stick. Booted as a USB stick by UEFI (OVMF
# without Secure Boot) on the `pc` machine, root at the console:
#   - the log says the stick is the one Kovalen started from;
#   - deleting or formatting a boot partition, and a new partition table,
#     are refused ("never change"), even with usbdisk=rw;
#   - `disk create usb0 1G raw` makes partition 4 after them.
# Then, on the host: only sectors 0-14 of the image changed (the
# protective MBR's entry, the GPT), the boot code and everything after
# (Limine's second stage, the boot partitions) is as it was, and the GPT
# is whole (sgdisk -v, when installed) with its backup at the stick's end.
# Last, the changed stick is started again by UEFI and by a BIOS, on `pc`
# and on `q35`: each must reach the console and see partition 4.
# Options: TIMEOUT=s (seconds per expected line, default 180).
# =============================================================================
set -u
W=build/gpt-stick-test
ROOT=build/iso_root-kovalen
TIMEOUT="${TIMEOUT:-180}"
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"

[ -f "$ROOT/boot/limine/efiboot.img" ] || { echo "error: $ROOT is missing (make kovalen.iso)" >&2; exit 2; }
for tool in qemu-system-x86_64 python3 xorriso; do
    command -v "$tool" >/dev/null || { echo "error: $tool is not installed" >&2; exit 2; }
done
[ -f "$OVMF_CODE" ] && [ -f "$OVMF_VARS" ] || { echo "error: no OVMF ($OVMF_CODE)" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
rm -rf "${W:?}"
mkdir -p "$W"

# --- the stick ------------------------------------------------------------------
cp -a "$ROOT" "$W/root"
conf="$W/root/boot/limine/limine.conf"
awk '{ print } !done && /^    protocol: limine$/ { print "    cmdline: console usbdisk=rw"; done = 1 }' \
    "$conf" > "$conf.new" && mv "$conf.new" "$conf"
LIMINE_DIR=limine SHIM_DIR=shim PACK_QUIET=1 tools/secureboot/pack_iso.sh "$W/root" "$W/stick.iso" ||
    { echo "error: the stick could not be packed" >&2; exit 1; }
rm -rf "${W:?}/root"
truncate -s 2G "$W/stick.img"
dd if="$W/stick.iso" of="$W/stick.img" conv=notrunc bs=1M status=none

# boot NAME FIRMWARE MACHINE STEPS: start the stick, drive its console.
boot() {
    local name=$1 fw=$2 machine=$3 steps=$4 firmware=()
    if [ "$fw" = uefi ]; then
        cp "$OVMF_VARS" "$W/$name.vars"
        firmware=(-drive "if=pflash,format=raw,unit=0,readonly=on,file=$OVMF_CODE"
                  -drive "if=pflash,format=raw,unit=1,file=$W/$name.vars")
    fi
    timeout $((TIMEOUT * 6)) qemu-system-x86_64 "${ACCEL[@]}" -M "$machine" -m 1G "${firmware[@]}" \
        -drive "file=$W/stick.img,format=raw,if=none,id=stick" \
        -device qemu-xhci -device usb-storage,drive=stick,bootindex=0 \
        -display none -no-reboot -nic none -serial "file:$W/$name.log" \
        -monitor "unix:$W/$name.sock,server,nowait" >"$W/$name.qemu.txt" 2>&1 &
    local qemu=$! why
    why=$(python3 tests/console-drive.py "$W/$name.sock" "$W/$name.log" "$steps" "$TIMEOUT" 2>&1)
    local driven=$?
    sleep 1
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    rm -f "$W/$name.sock" "$W/$name.vars"
    [ $driven -eq 0 ] || { echo "$why"; return 1; }
}
text() { sed 's/\x1b\[[0-9;=?]*[a-zA-Z]//g' "$1" | tr -s ' \r' ' '; }
failures=0
verdict() {                                 # verdict NAME TEXT
    printf '  %-12s %s\n' "$1" "$2"
    [ "$2" = PASS ] || failures=$((failures + 1))
}

echo "==> A stick written from the ISO: a partition after its boot partitions"

# --- 1. at the console --------------------------------------------------------------
cat > "$W/first.steps" <<'EOF'
expect Session: console, because
expect Kovalen login:
sleep 2
type root
expect Password:
type toor
expect New password:
type secret12
expect The same again:
type secret12
expect @kovalen:
sleep 2
type disk delete usb0p2
expect Type the disk's name
type usb0
expect Type the partition's name
type usb0p2
expect @kovalen:
type disk format usb0p3
expect Type the disk's name
type usb0
expect Type the partition's name
type usb0p3
expect @kovalen:
type disk new-table usb0 gpt
expect Type the disk's name
type usb0
expect @kovalen:
type disk create usb0 1G raw
expect Type the disk's name
type usb0
expect @kovalen:
sleep 2
EOF
why=$(boot first uefi pc "$W/first.steps")
v=PASS
[ -n "$why" ] && v="FAIL: $why"
t=$(text "$W/first.log")
if [ "$v" = PASS ]; then
    if grep -q "KERNEL CRASH\|RESCUE CONSOLE TAKES OVER" <<<"$t"; then
        v="FAIL: $(grep -m1 "KERNEL CRASH\|RESCUE CONSOLE" <<<"$t")"
    elif ! grep -q "usb0: the stick Kovalen started from: its boot partitions (the first [0-9]* MiB) stay read-only" <<<"$t"; then
        v="FAIL: the stick was not recognised as the one Kovalen started from"
    elif [ "$(grep -c "job [0-9]* failed: usb0 holds the system Kovalen started from.*never change" <<<"$t")" != 3 ]; then
        v="FAIL: not every change to the boot partitions was refused"
    elif ! grep -q "Partition usb0p4 (1 GiB) was created" <<<"$t"; then
        v="FAIL: no partition after the boot partitions - $(grep -m1 "job [0-9]* failed: .*create\|disk: " <<<"$t")"
    fi
fi
verdict create "$v"

# --- 2. what was written --------------------------------------------------------------
v=PASS
size=$(stat -c %s "$W/stick.iso")
changed=$(cmp -l -n 7680 "$W/stick.iso" "$W/stick.img" | awk '{ print int(($1 - 1) / 512) }' | sort -un | tr '\n' ' ')
if ! cmp -s -n 446 "$W/stick.iso" "$W/stick.img"; then
    v="FAIL: the boot code changed"
elif ! cmp -s -i 7680 -n $((size - 7680)) "$W/stick.iso" "$W/stick.img"; then
    v="FAIL: the image changed after sector 15 (the boot partitions or Limine's stages)"
elif [ "$changed" != "0 1 2 " ]; then
    v="FAIL: sectors written at the start: $changed(expected 0 1 2)"
elif [ "$(tail -c 512 "$W/stick.img" | head -c 8)" != "EFI PART" ]; then
    v="FAIL: no GPT backup at the stick's end"
elif command -v sgdisk >/dev/null && ! sgdisk -v "$W/stick.img" 2>&1 | grep -q "No problems found"; then
    v="FAIL: sgdisk -v: $(sgdisk -v "$W/stick.img" 2>&1 | grep -iv "^$\|warning" | head -n 2 | tr '\n' ' ')"
fi
verdict written "$v"

# --- 3. it still starts -----------------------------------------------------------------
cat > "$W/again.steps" <<'EOF'
expect Kovalen login:
sleep 5
EOF
for run in "uefi pc" "bios pc" "uefi q35" "bios q35"; do
    set -- $run
    name="again-$1-$2"
    why=$(boot "$name" "$1" "$2" "$W/again.steps")
    v=PASS
    [ -n "$why" ] && v="FAIL: $why"
    t=$(text "$W/$name.log")
    if [ "$v" = PASS ]; then
        if grep -q "KERNEL CRASH\|RESCUE CONSOLE TAKES OVER" <<<"$t"; then
            v="FAIL: $(grep -m1 "KERNEL CRASH\|RESCUE CONSOLE" <<<"$t")"
        elif ! grep -q "Partition 4: usb0p4" <<<"$t"; then
            v="FAIL: partition 4 not seen"
        elif ! grep -q "usb0: the stick Kovalen started from" <<<"$t"; then
            v="FAIL: the stick was not recognised as the one Kovalen started from"
        fi
    fi
    verdict "$name" "$v"
done

if [ $failures -eq 0 ]; then
    echo "==> THE STICK TAKES A PARTITION AFTER ITS BOOT PARTITIONS AND STILL STARTS (logs in $W/)"
    exit 0
fi
echo "==> $failures CASE(S) FAILED (logs in $W/)"
exit 1
