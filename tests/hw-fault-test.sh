#!/usr/bin/env bash
# =============================================================================
# hw-fault-test.sh - hardware that fails while Kovalen runs (boot hardening
# item 10, PLAN.md; the boot-time half is tests/hw-matrix.sh).
#
#   tests/hw-fault-test.sh            (make test-hw-faults; after
#                                      `make build/kovalen-satarw.iso`)
#
# QEMU breaks the hardware on purpose: its blkdebug layer makes a disk's
# reads or writes fail, and its monitor pulls devices out and the network
# cable. Three boots of the development stick with "sata=rw" on its first
# entry (build/kovalen-satarw.iso: without it every SATA disk is
# read-only, and the dying disk below would never be written):
#   1. unreadable  a SATA disk, an NVMe SSD and a USB stick whose every read
#                  fails: each is reported by its name, nothing is mounted,
#                  and the boot reaches the login screen.
#   2. dying       a SATA disk (FAT32, the security store) that fails every
#                  read and write after its first cache flush. The block
#                  cache keeps what it couldn't write (quarantined, G5),
#                  says so loudly and makes the disk read-only; root then
#                  chooses a new password at the login screen, and that
#                  change must be REFUSED as not saved - never reported as
#                  done while the disk can't take it.
#   3. unplugged   a USB stick is pulled out (unmounted cleanly), the USB
#                  keyboard is pulled and plugged back (found again), the
#                  network cable is pulled and plugged back (address given
#                  up, then DHCP again).
# No boot may crash. Logs are kept in build/hw-fault-test/.
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
W=build/hw-fault-test
TIMEOUT="${TIMEOUT:-120}"
ISO="${ISO:-build/kovalen-satarw.iso}"
[ -f "$ISO" ] || { echo "error: $ISO is missing (make $ISO)" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
MKFS="$(command -v mkfs.fat || command -v /sbin/mkfs.fat || command -v /usr/sbin/mkfs.fat || true)"
[ -n "$MKFS" ] || { echo "error: mkfs.fat is not installed (dosfstools)" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
mkdir -p "$W"
rm -f "$W"/*.log "$W"/*.img "$W"/*.conf "$W"/*.steps "$W"/*.txt "$W"/*.sock
W=$(cd "$W" && pwd)                 # blkdebug wants whole paths

fat_disk() {                        # fat_disk FILE LABEL: 64 MiB, FAT32
    truncate -s 64M "$1" && "$MKFS" -F 32 -n "$2" "$1" >/dev/null
}

# Every read fails. (blkdebug: without iotype a rule matches every kind.)
cat > "$W/unreadable.conf" <<'EOF'
[inject-error]
event = "read_aio"
iotype = "read"
errno = "5"
EOF
# Healthy until the first flush, then every read and write fails.
cat > "$W/dying.conf" <<'EOF'
[set-state]
state = "1"
event = "flush_to_disk"
new_state = "2"

[inject-error]
state = "2"
event = "read_aio"
iotype = "read"
errno = "5"

[inject-error]
state = "2"
event = "write_aio"
iotype = "write"
errno = "5"
EOF

broken() {                          # broken IMAGE CONF ID: a -drive argument
    echo "driver=raw,file.driver=blkdebug,file.config=$2,file.image.filename=$1,if=none,id=$3"
}

failures=0
# run NAME STEPS-FILE QEMU-ARGS...: boot, drive the steps; then check()
run() {
    local name=$1 steps=$2
    shift 2
    local log="$W/$name.log" sock="$W/$name.sock"
    timeout $((TIMEOUT * 8)) qemu-system-x86_64 "${ACCEL[@]}" -m 1G -smp 2 \
        -cdrom "$ISO" -boot d -vga std -display none -no-reboot \
        -serial "file:$log" -monitor "unix:$sock,server,nowait" "$@" \
        >"$W/$name.txt" 2>&1 &
    local qemu=$!
    local why
    why=$(python3 tests/console-drive.py "$sock" "$log" "$steps" "$TIMEOUT" 2>&1)
    local driven=$?
    sleep 1
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    TEXT=$(sed 's/\x1b\[[0-9;=?]*[a-zA-Z]//g' "$log" | tr -s ' \r' ' ')
    VERDICT=""
    [ $driven -eq 0 ] || VERDICT="FAIL: $why"
    if [ -z "$VERDICT" ] && grep -q "KERNEL CRASH\|PANIC\|RESCUE CONSOLE TAKES OVER" <<<"$TEXT"; then
        VERDICT="FAIL: $(grep -m1 "KERNEL CRASH\|PANIC\|RESCUE CONSOLE" <<<"$TEXT")"
    fi
}
report() {                          # report NAME
    [ -n "$VERDICT" ] || VERDICT=PASS
    printf '  %-11s %s\n' "$1" "$VERDICT"
    [ "$VERDICT" = PASS ] || failures=$((failures + 1))
}

echo "==> Hardware failing while Kovalen runs (QEMU fault injection)"

# ---- 1. unreadable disks ----------------------------------------------------
fat_disk "$W/sata.img" SATA && fat_disk "$W/nvme.img" NVME && fat_disk "$W/usb.img" USB
cat > "$W/unreadable.steps" <<'EOF'
expect screen lent to 'login'
sleep 2
EOF
run unreadable "$W/unreadable.steps" -nic none \
    -drive "$(broken "$W/sata.img" "$W/unreadable.conf" d0)" \
    -device ahci,id=ahci -device ide-hd,drive=d0,bus=ahci.0 \
    -drive "$(broken "$W/nvme.img" "$W/unreadable.conf" d1)" \
    -device nvme,drive=d1,serial=hwfault \
    -drive "$(broken "$W/usb.img" "$W/unreadable.conf" d2)" \
    -device qemu-xhci -device usb-storage,drive=d2
if [ -z "$VERDICT" ]; then
    for disk in sata0 nvme0 usb0; do
        grep -q "$disk: the disk's first sector could not be read" <<<"$TEXT" ||
            { VERDICT="FAIL: $disk's read errors were not reported by its name"; break; }
    done
fi
if [ -z "$VERDICT" ] && grep -q "\[ WARN \] : " <<<"$TEXT"; then
    VERDICT="FAIL: a warning without the disk's name: $(grep -m1 "\[ WARN \] : " <<<"$TEXT")"
fi
if [ -z "$VERDICT" ] && grep -q "mounted at /disk" <<<"$TEXT"; then
    VERDICT="FAIL: an unreadable disk was mounted"
fi
report unreadable

# ---- 2. a disk that dies ----------------------------------------------------
fat_disk "$W/dying.img" DYING
cat > "$W/dying.steps" <<'EOF'
expect mounted at /disk
expect writes keep failing - the disk is read-only now
expect screen lent to 'login'
sleep 4
# The login screen's first stage: Enter opens the sign-in.
key ret
type root
type toor
sleep 2
type secret12
type secret12
expect new password could not be saved
expect Session: the desktop is ready
EOF
run dying "$W/dying.steps" -nic none \
    -drive "$(broken "$W/dying.img" "$W/dying.conf" d0)" \
    -device ahci,id=ahci -device ide-hd,drive=d0,bus=ahci.0
if [ -z "$VERDICT" ] && grep -q "password: root: password changed" <<<"$TEXT"; then
    VERDICT="FAIL: the password change was reported as saved on a disk that refused it"
fi
report dying

# ---- 3. unplugged hardware --------------------------------------------------
fat_disk "$W/stick.img" STICK
cat > "$W/unplugged.steps" <<'EOF'
# The login screen and the DHCP address come in either order: both are
# checked after the run.
expect usb0: FAT32 "STICK" mounted
sleep 25
monitor device_del stick
expect usb0: unmounted
monitor device_del kb
expect USB: device 0627:0001 on port
expect unplugged
sleep 2
monitor device_add usb-kbd,id=kb2
expect USB keyboard: 0627:0001
monitor set_link n0 off
expect eth0: IPv4 address released
sleep 2
monitor set_link n0 on
expect cable plugged in
expect eth0: IPv4 address
EOF
run unplugged "$W/unplugged.steps" \
    -netdev user,id=n0 -device e1000,netdev=n0 \
    -drive "file=$W/stick.img,format=raw,if=none,id=d0" \
    -device qemu-xhci -device usb-storage,drive=d0,id=stick \
    -device usb-kbd,id=kb
for line in "screen lent to 'login'" "eth0: IPv4 address 10."; do
    [ -n "$VERDICT" ] || grep -q "$line" <<<"$TEXT" || VERDICT="FAIL: no \"$line\" before the faults"
done
report unplugged

if [ $failures -eq 0 ]; then
    echo "==> FAILING HARDWARE IS REPORTED AND SURVIVED (logs in $W/)"
    exit 0
fi
echo "==> $failures HARDWARE FAULT CASE(S) FAILED (logs in $W/)"
exit 1
