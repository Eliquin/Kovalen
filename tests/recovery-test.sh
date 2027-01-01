#!/usr/bin/env bash
# =============================================================================
# recovery-test.sh - recovery without a desktop (PLAN.md Boot hardening item
# 8), end to end: the boot menu's rescue entry is booted as it is in the
# menu, and the repairs are typed at its console (tests/console-drive.py
# types through QEMU's monitor and reads the answers from the serial log).
#
#   tests/recovery-test.sh       (make test-recovery; after `make release`
#                                 and `make kovalen.iso`)
#
#   dev-rescue       the development stick's "Kovalen (rescue console)"
#                    entry, a FAT32 disk attached: the rescue console with
#                    its reason and the repair commands; root logs in;
#                    `bootcheck` finds every file matching, at boot and
#                    now; the kernel's log is on the disk
#                    (Kovalen/Logs/kernel.log, fs/logkeep.h); `fsck
#                    /disk` finds no problems; an account is
#                    made and its password set again with `passwd NAME`;
#                    initk never started; `help` doesn't list `service`
#   release-rescue   the release stick's rescue entry, a picture changed
#                    on it: the boot left it out, and `bootcheck` says
#                    so - met without an optional file, naming it
#   dev-homes-release  the development stick's rescue entry, the FAT32
#                    system disk on a GPT disk with free space: no new
#                    partition while it holds root's home; after `homes
#                    release` there is one, and `homes attach` brings the
#                    homes back with their files
#   dev-no-accountk  the development stick without /bin/accountk: the
#                    rescue console can't check a password, so it stays
#                    locked, says why and tries again every 30 s - it
#                    never asks for a login (docs/SERVICES.md section 13)
#
# Each boots the entry by its place in the menu (default_entry), with two
# words added to it: test-keep-default-password, so the script can log in
# as root with the built-in password without choosing a new one (a
# release kernel ignores that word: it weakens security, so the release
# case chooses a new password as an owner would), and sata=rw - the
# system disk here is SATA, read-only without it (G6).
# Options: TIMEOUT=s (seconds per step, default 150); ONLY=CASE runs one.
# =============================================================================
set -u
W=build/recovery-test
. tests/stick-lib.sh
stick_lib_check
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
command -v mkfs.fat >/dev/null || { echo "error: mkfs.fat is not installed" >&2; exit 2; }

ENTRY_NAME="Kovalen (rescue console)"
WINDOWS_DISK=build/test-windows-disk.img

# pick_rescue STICK [ENTRY CMDLINE]: boot the rescue entry (or ENTRY,
# whose cmdline must be CMDLINE) by default, with the test word.
pick_rescue() {
    local conf="$1/boot/limine/limine.conf" entry="${2:-$ENTRY_NAME}" line="${3:-rescue}" n
    n=$(grep '^/' "$conf" | grep -nxF "/$entry" | cut -d: -f1)
    [ -n "$n" ] || { echo "pick_rescue: no entry '$entry' in the menu" >&2; return 1; }
    grep -qxF "    cmdline: $line" "$conf" ||
        { echo "pick_rescue: no entry with cmdline '$line'" >&2; return 1; }
    sed -i "s/^timeout: .*/timeout: 1\ndefault_entry: $n/" "$conf"
    sed -i "s/^    cmdline: $line\$/    cmdline: $line test-keep-default-password sata=rw/" "$conf"
}

# The steps typed at the console, per case.
steps_login() {
    cat <<'EOF'
expect RESCUE CONSOLE: chosen from the boot menu (Kovalen - rescue console)
expect boot, bootcheck   how this boot went
expect help recovery     getting files off a disk, step by step
expect login:
type root
expect Password:
type toor
EOF
}

steps_common() {
    steps_login
    echo "expect root@kovalen:"
}

steps_dev() {
    steps_common
    cat <<'EOF'
type help
expect The rescue console: no service runs
expect Longer than the screen?
type bootcheck
expect At boot (development build, policy development): met: every boot file matched its hash
expect all match the list.
type ls /disk/Kovalen/Logs
expect kernel.log
type fsck /disk
expect No problems found.
type users create alice
expect New password:
type first123
expect The same again:
type first123
expect Account 'alice' created
type passwd alice
expect New password:
type second22
expect The same again:
type second22
expect The password of alice was changed
EOF
}

steps_release() {
    steps_login
    cat <<'EOF'
expect still has the built-in password. Choose a new one now
expect New password:
type rescue12
expect The same again:
type rescue12
expect Password changed
expect root@kovalen:
type bootcheck
expect At boot (release build, policy release): met without some optional files (left out)
expect First file left out: /boot/res/wallpaper.png
expect all match the list.
EOF
}

# Recovering files in the rescue console: a Windows laptop's NVMe disk
# (GPT, NTFS, exFAT; attached read-only) and a USB stick are mounted by
# hand - no disk service runs here - and a file is read from Windows and
# copied onto the stick - the only FAT32 disk, as on a laptop, so it must
# not become a system disk (its own files stay where they are). The NVMe disk is never written (nvme=rw is not
# given, and QEMU holds it read-only too).
steps_recover() {
    steps_common
    cat <<'EOF2'
type disks
expect nvme0p2
type mount nvme0p2
expect nvme0p2 is already mounted at
type umount nvme0p2
expect (nvme0p2)
expect root@kovalen:
type mount nvme0p2 /windows
expect nvme0p2 mounted at /windows
type umount usb0
expect (usb0)
expect root@kovalen:
type mount usb0 /rescued
expect usb0 mounted at /rescued
type cat /windows/Users/Test/Documents/hello.txt
expect Hello from NTFS
type echo hi > /windows/a.txt
expect echo: can't write /windows/a.txt: /windows is read-only: the NVMe SSD is read-only
type cp /windows/Users/Test/Documents/hello.txt /rescued
expect Copied /windows/Users/Test/Documents/hello.txt to /rescued/hello.txt
expect root@kovalen:
type help recovery
expect 4. Copy: recover or image?
expect Never 'format' or 'disk delete'
type recover /windows/Users /rescued
expect files copied and checked
expect All of /windows/Users was listed and looked at.
type search --in /rescued hello
expect /rescued/Users/Test/Documents/hello.txt
type du /rescued
expect in all
type sync
expect All data written to the disks.
expect root@kovalen:
EOF2
}

# `homes release` (session/homes.h): the disk holding the homes (a FAT32
# system disk, the first partition of a GPT disk) can't get a new
# partition while root is logged in; released, it can, nothing on it is
# lost, and `homes attach` brings the homes back.
steps_homes() {
    steps_common
    cat <<'EOF'
type homes
expect The homes are on a FAT32 disk, NOT encrypted: /home is /disk/Kovalen/Home.
type echo kept on the stick > /home/root/kept.txt
expect root@kovalen:
type disk create sata0 8M raw
expect Type the disk's name (sata0) to continue
type sata0
expect holds the home folders of the person logged in
type homes release
expect Your homes are now in memory; nothing is lost on the disk; they come back at the
expect next login (or 'homes attach').
type homes
expect The homes are RELEASED
type disk create sata0 8M raw
expect Type the disk's name (sata0) to continue
type sata0
expect was created. It is not formatted yet.
expect root@kovalen:
type mount sata0p1 /disk
expect root@kovalen:
type homes attach
expect The homes are back: /home is /disk/Kovalen/Home.
type cat /home/root/kept.txt
expect kept on the stick
EOF
}

steps_noaccounts() {
    cat <<'EOF'
expect RESCUE CONSOLE: chosen from the boot menu (Kovalen - rescue console)
expect THE ACCOUNT SERVICE CAN'T RUN (/bin/accountk is missing)
expect The console never opens without a password
expect trying again in 30 s
# 30 s later it tries again (and again), still locked.
expect Starting the account service to check root's password
expect Starting the account service to check root's password
EOF
}

disk() {
    rm -f "$1"
    truncate -s 64M "$1" && mkfs.fat -F 32 -n RECOVERY "$1" >/dev/null &&
        mmd -i "$1" ::/Kovalen ::/Kovalen/Home   # a system disk already (the rescue
                                                 # console sets up no new one)
}

# A GPT disk: a 32 MiB FAT32 system disk first, 31 MiB free after it.
gpt_disk() {
    rm -f "$1"
    truncate -s 64M "$1" &&
        printf 'label: gpt\nstart=2048, size=65536, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n' |
        sfdisk --quiet "$1" >/dev/null &&
        mkfs.fat -F 32 -n RECOVERY --offset 2048 "$1" 32768 >/dev/null 2>&1 &&
        MTOOLS_SKIP_CHECK=1 mmd -i "$1@@1048576" ::/Kovalen ::/Kovalen/Home
}

# run NAME STICK STEPS [UNLOAD]: make, boot and drive one case (UNLOAD:
# a file the boot loader is no longer told to load).
run() {
    [ -n "${ONLY:-}" ] && [ "$1" != "$ONLY" ] && { echo "SKIP $1: ONLY=$ONLY"; return; }
    local name="$1" stick="$2" steps="$3" missing="${4:-}" root
    root=$([ "$stick" = release ] && echo "$RELEASE_ROOT" || echo "$DEV_ROOT")
    rm -rf "${W:?}/$name"
    cp -a "$root" "$W/$name" || return 1
    if [ "$steps" = recover ]; then
        pick_rescue "$W/$name" "Kovalen (rescue console, writing to USB disks)" \
            "rescue usbdisk=rw" || { echo "FAIL $name: the stick could not be made"; return; }
    else
        pick_rescue "$W/$name" || { echo "FAIL $name: the stick could not be made"; return; }
    fi
    [ "$stick" = release ] && { change "$W/$name" /boot/res/wallpaper.png ||
                                { echo "FAIL $name: no wallpaper to change"; return; }; }
    [ -n "$missing" ] && { unload "$W/$name" "$missing" ||
                           { echo "FAIL $name: $missing still loaded"; return; }; }
    if ! pack "$name"; then
        echo "FAIL $name: the stick could not be packed ($(head -c 300 "$W/$name.pack.txt"))"
        return
    fi
    rm -rf "${W:?}/$name"
    if [ "$steps" = homes ]; then
        gpt_disk "$W/$name.img" || { echo "FAIL $name: no GPT disk"; return; }
    else
        disk "$W/$name.img"
    fi
    "steps_$steps" > "$W/$name.steps"
    local log="$W/$name.log" sock="$W/$name.monitor"
    rm -f "$log" "$sock"
    local extra=() disks=(-drive "file=$W/$name.img,format=raw,if=none,id=d0"
                          -device ahci,id=a0 -device ide-hd,drive=d0,bus=a0.0)
    if [ "$steps" = recover ]; then
        disks=()    # as on a laptop: the stick to copy onto is the only FAT32 disk
        extra=(-drive "file=$WINDOWS_DISK,if=none,id=win,format=raw,readonly=on"
               -device nvme,drive=win,serial=WINDISK
               -drive "file=$W/$name.usb,if=none,id=usb,format=raw"
               -device qemu-xhci,id=xhci -device usb-storage,drive=usb,bus=xhci.0)
        rm -f "$W/$name.usb"; truncate -s 48M "$W/$name.usb"
        mkfs.fat -F 32 -n RESCUED "$W/$name.usb" >/dev/null
        echo "already here" > "$W/$name.mine.txt"
        mcopy -i "$W/$name.usb" "$W/$name.mine.txt" ::/mine.txt
    fi
    qemu-system-x86_64 "${ACCEL[@]}" -m 1G -cdrom "$W/$name.iso" -boot d -display none \
        -no-reboot -serial "file:$log" -monitor "unix:$sock,server,nowait" -nic none \
        "${disks[@]}" "${extra[@]}" >/dev/null 2>"$W/$name.qemu.txt" &
    local qemu=$!
    local verdict
    if verdict=$(python3 tests/console-drive.py "$sock" "$log" "$W/$name.steps" "$TIMEOUT"); then
        if grep -aq "initk: process 1\|Session: login screen started" "$log"; then
            verdict="FAIL: the services started"
        elif grep -aq "KERNEL CRASH" "$log"; then
            verdict="FAIL: kernel crash"
        elif grep -aq "service list " "$log"; then
            verdict="FAIL: the rescue console offers 'service list', but no service runs there"
        elif grep -aq "  service    the system services" "$log"; then
            verdict="FAIL: 'help' in the rescue console lists 'service', but no service runs there"
        elif [ "$steps" = noaccounts ] && grep -aq "login:\|root@kovalen:/" "$log"; then
            verdict="FAIL: the console opened with no account service"
        elif [ "$steps" = dev ] && { sleep 3; ! mtype -i "$W/$name.img" \
                ::/Kovalen/Logs/kernel.log 2>/dev/null | grep -aq "Boot complete"; }; then
            verdict="FAIL: the log was not kept on the disk (Kovalen/Logs/kernel.log)"
        elif [ "$steps" = recover ] && { sleep 3; ! mtype -i "$W/$name.usb" ::/hello.txt \
                2>/dev/null | grep -q "Hello from NTFS"; }; then
            verdict="FAIL: the file from Windows is not on the USB stick"
        elif [ "$steps" = recover ] && ! { mtype -i "$W/$name.usb" ::/Users/Test/big.bin \
                2>/dev/null | cmp -s - <(python3 -c "import sys; sys.stdout.buffer.write(b''.join(
                i.to_bytes(4,'little') for i in range(3*1024*1024//4)))"); }; then
            verdict="FAIL: recover's copy of Users/Test/big.bin differs from Windows' file"
        elif [ "$steps" = recover ] && ! mtype -i "$W/$name.usb" ::/mine.txt 2>/dev/null |
                grep -q "already here"; then
            verdict="FAIL: the stick's own file was moved or lost"
        else
            verdict=PASS
        fi
    else
        verdict="FAIL: $verdict"
    fi
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    rm -f "$W/$name.iso" "$W/$name.img" "$W/$name.usb" "$W/$name.mine.txt" "$sock"
    echo "$verdict $name"
}

echo "==> Booting the rescue entry of each stick and repairing at its console"
run dev-rescue dev dev > "$W/dev-rescue.result" &
run release-rescue release release > "$W/release-rescue.result" &
run dev-no-accountk dev noaccounts /boot/bin/accountk > "$W/dev-no-accountk.result" &
run dev-homes-release dev homes > "$W/dev-homes-release.result" &
if [ -s "$WINDOWS_DISK" ]; then
    run dev-recover dev recover > "$W/dev-recover.result" &
else
    echo "SKIP dev-recover: no $WINDOWS_DISK (make test makes it)" > "$W/dev-recover.result"
fi
wait
failed=0
for r in "$W"/*.result; do
    cat "$r"
    grep -q '^PASS\|^SKIP' "$r" || failed=$((failed + 1))
done
echo
if [ "$failed" = 0 ]; then
    echo "==> RECOVERY WORKS FROM THE RESCUE CONSOLE (logs in $W/)"
    exit 0
fi
echo "==> $failed CASE(S) FAILED (logs in $W/)"
exit 1
