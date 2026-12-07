#!/usr/bin/env bash
# =============================================================================
# hw-matrix.sh - boot Kovalen on many different (virtual) machines.
#
# `make test` checks the kernel's parts one by one, on one machine. This
# checks the WHOLE boot - every initialisation step, then the session
# (desktop or console) - on machines that differ the way real ones do:
# little and lots of RAM, BIOS and UEFI, one or four CPUs, old and new CPU
# models, no ACPI, no HPET, no PS/2 controller, no screen at all, other
# graphics cards (among them VMware's own SVGA), no disk, an empty disk, a
# disk full of garbage, a GPT disk, a different chipset, no network card,
# an unsupported one, two; sound cards (one, two, one without a codec).
#
# For each machine we read its serial log (the kernel's klog lines, with
# time stamps) and check, in this order:
#   1. no kernel crash report ("*** KERNEL CRASH ***") ever appears
#   2. the boot finishes                  "Boot complete in ..."
#   3. the session ends up where it should:
#        desktop: "Session: login screen started" and "Graphics: screen
#                 lent to 'login'", and SETTLE_SECONDS later the login
#                 screen has neither crashed nor stopped, no service has
#                 failed and the rescue console has not taken over (the
#                 desktop itself comes after a login: tests/ has those)
#        console: "Session: console, because <the expected reason>"
#        rescue:  "Rescue: THE RESCUE CONSOLE TAKES OVER: <reason>" and
#                 the console's login prompt
# A case passes only if all hold. The serial logs stay in build/hw-matrix/
# for reading (`less -R build/hw-matrix/<case>.log`).
#
# The machines boot the normal kernel from special ISOs that differ only in
# limine.conf (GNUmakefile: hw-matrix): no menu wait; the console entry
# picked; the desktop program left out; or initk=off (no services: the
# kernel's rescue console).
#
# Usage:   make hw-matrix                 (builds the ISOs, runs every case)
#          tests/hw-matrix.sh [case...]   (just these cases; after a build)
# Options: JOBS=n        machines booting at once (default: CPU count, max 4)
#          TIMEOUT=s     seconds per machine (default 120; no KVM is slow)
# Exit status 0 only if every case passed.
# =============================================================================
set -u

OUT=build/hw-matrix
ISO=build/kovalen-matrix.iso
ISO_CONSOLE=build/kovalen-matrix-console.iso
ISO_NODESKTOP=build/kovalen-matrix-nodesktop.iso
ISO_RESCUE=build/kovalen-matrix-rescue.iso
# A broken session or service on a machine that should reach the login screen.
SESSION_BROKEN='Session: (login|desktop) (crashed|stopped|closed)|login screen keeps failing|sessionk: the login screen ended|-> failed|Rescue: THE RESCUE'
OVMF="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
TIMEOUT="${TIMEOUT:-120}"
SETTLE_SECONDS=6
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
[ "$JOBS" -gt 4 ] && JOBS=4

for f in "$ISO" "$ISO_CONSOLE" "$ISO_NODESKTOP" "$ISO_RESCUE"; do
    if [ ! -f "$f" ]; then
        echo "error: $f is missing - run 'make hw-matrix'" >&2
        exit 2
    fi
done
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
mkdir -p "$OUT"

ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)

# --- the disks the cases use ------------------------------------------------
make_disks() {
    # A blank disk: no partition table at all.
    [ -f "$OUT/disk-empty.img" ] || truncate -s 32M "$OUT/disk-empty.img"
    # Garbage: random bytes everywhere, including where tables would be.
    [ -f "$OUT/disk-garbage.img" ] ||
        head -c $((32 * 1024 * 1024)) /dev/urandom > "$OUT/disk-garbage.img"
    # A GPT disk with one partition (formatted FAT32 if mkfs.fat exists).
    if [ ! -f "$OUT/disk-gpt.img" ] && command -v sfdisk >/dev/null; then
        truncate -s 64M "$OUT/disk-gpt.img"
        printf 'label: gpt\nstart=2048, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n' |
            sfdisk -q "$OUT/disk-gpt.img" >/dev/null 2>&1
    fi
    # An MBR disk whose partition entry points past the end of the disk.
    if [ ! -f "$OUT/disk-badmbr.img" ]; then
        truncate -s 16M "$OUT/disk-badmbr.img"
        # Partition 1: type 0x0C (FAT32 LBA), start sector 0x7FFFFFF0,
        # 0x10000000 sectors - far beyond 16 MiB. Then the 55 AA signature.
        printf '\x80\x00\x00\x00\x0c\x00\x00\x00\xf0\xff\xff\x7f\x00\x00\x00\x10' |
            dd of="$OUT/disk-badmbr.img" bs=1 seek=446 conv=notrunc status=none
        printf '\x55\xaa' | dd of="$OUT/disk-badmbr.img" bs=1 seek=510 conv=notrunc status=none
    fi
}
# A disk like a Windows laptop's (NTFS, exFAT, FAT32 partitions), if the
# host has the tools to make one (tests/make-test-disk.sh); else a blank one.
WINDISK="build/test-windows-disk.img"
make_windows_disk() {
    if [ ! -s "$WINDISK" ] && command -v mkntfs >/dev/null && command -v mkfs.exfat >/dev/null; then
        tests/make-test-disk.sh "$WINDISK.new" >/dev/null 2>&1 && mv "$WINDISK.new" "$WINDISK"
    fi
    [ -s "$WINDISK" ] || { WINDISK="$OUT/disk-empty.img"; HAVE_WINDISK=0; }
}
HAVE_WINDISK=1

disk() {  # disk FILE -> the QEMU arguments for a SATA disk
    echo "-device ahci,id=ahci -drive id=d0,if=none,format=raw,file=$1 -device ide-hd,drive=d0,bus=ahci.0"
}

# --- the cases --------------------------------------------------------------
# name | iso | expected session | extra QEMU arguments
# Expected: "desktop", or "console:<words from the reason>".
CASES=(
"baseline-bios      |$ISO          |desktop                   |-m 256M"
"uefi               |$ISO          |desktop                   |-m 256M -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"ram-64M            |$ISO          |desktop                   |-m 64M"
"ram-4G             |$ISO          |desktop                   |-m 4G"
"ram-4G-uefi        |$ISO          |desktop                   |-m 4G -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"smp-4              |$ISO          |desktop                   |-m 256M -smp 4"
"smp-8              |$ISO          |desktop                   |-m 512M -smp 8"
"smp-2-uefi         |$ISO          |desktop                   |-m 256M -smp 2 -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"q35-smp-4-uefi     |$ISO          |desktop                   |-m 256M -M q35 -smp 4 -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"cpu-qemu64         |$ISO          |desktop                   |-m 256M -cpu qemu64"
"cpu-max            |$ISO          |desktop                   |-m 256M -cpu max"
"no-acpi            |$ISO          |desktop                   |-m 256M -machine acpi=off"
"no-hpet            |$ISO          |desktop                   |-m 256M -machine hpet=off"
"no-ps2             |$ISO          |desktop                   |-m 256M -machine i8042=off"
"no-vmport          |$ISO          |desktop                   |-m 256M -machine vmport=off"
"usb-tablet         |$ISO          |desktop                   |-m 256M -usb -device usb-tablet"
"vga-vmware         |$ISO          |desktop                   |-m 256M -vga vmware"
"vga-1920x1080      |$ISO          |desktop                   |-m 256M -vga none -device VGA,xres=1920,yres=1080"
"vga-cirrus         |$ISO          |console:bits per pixel     |-m 256M -vga cirrus"
"no-screen          |$ISO          |console:no usable screen   |-m 256M -vga none"
"q35                |$ISO          |desktop                   |-m 256M -M q35"
"q35-uefi           |$ISO          |desktop                   |-m 256M -M q35 -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"no-pit-uefi        |$ISO          |desktop                   |-m 256M -M q35,pit=off,hpet=off -smp 4 -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"no-pit-1cpu-uefi   |$ISO          |desktop                   |-m 256M -M q35,pit=off,hpet=off -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"laptop-like-uefi   |$ISO          |desktop                   |-m 1G -M q35,pit=off,hpet=off,i8042=off -smp 4 -cpu max -device qemu-xhci -device usb-kbd -device usb-mouse -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"usb-only-uefi      |$ISO          |desktop                   |-m 512M -M q35,i8042=off -smp 2 -drive if=pflash,format=raw,readonly=on,file=$OVMF -device qemu-xhci -device usb-kbd -device usb-mouse"
"laptop-disks-uefi  |$ISO          |desktop                   |-m 1G -M q35,pit=off,hpet=off,i8042=off -smp 4 -cpu max -drive if=pflash,format=raw,readonly=on,file=$OVMF -device qemu-xhci -device usb-kbd -device usb-mouse -drive id=nv,if=none,format=raw,snapshot=on,file=WINDISK -device nvme,serial=SSD,drive=nv -drive id=us,if=none,format=raw,snapshot=on,file=WINDISK -device usb-storage,drive=us"
"iommu-laptop-uefi  |$ISO          |desktop                   |-m 1G -M q35,pit=off,hpet=off,i8042=off -device intel-iommu -smp 4 -cpu max -drive if=pflash,format=raw,readonly=on,file=$OVMF -device qemu-xhci -device usb-kbd -device usb-mouse -drive id=nv,if=none,format=raw,snapshot=on,file=WINDISK -device nvme,serial=SSD,drive=nv -drive id=us,if=none,format=raw,snapshot=on,file=WINDISK -device usb-storage,drive=us"
"iommu-no-passthru  |$ISO          |desktop                   |-m 512M -M q35 -device intel-iommu,pt=false -device qemu-xhci -device usb-tablet"
"iommu-48bit-cache  |$ISO          |desktop                   |-m 512M -M q35 -device intel-iommu,aw-bits=48,caching-mode=on -device qemu-xhci -device usb-tablet"
"iommu-ram-4G       |$ISO          |desktop                   |-m 4G -M q35 -device intel-iommu -device qemu-xhci -device usb-tablet"
"iommu-intremap-smp4|$ISO          |desktop                   |-m 1G -M q35,i8042=off -device intel-iommu,intremap=on -smp 4 -device qemu-xhci -device usb-kbd -device usb-mouse -drive id=nv,if=none,format=raw,snapshot=on,file=WINDISK -device nvme,serial=SSD,drive=nv -audiodev none,id=a -device ich9-intel-hda -device hda-duplex,audiodev=a"
"iommu-intremap-uefi|$ISO          |desktop                   |-m 512M -M q35 -device intel-iommu,intremap=on -drive if=pflash,format=raw,readonly=on,file=$OVMF -device qemu-xhci -device usb-tablet -nic user,model=e1000e"
"usb-disk-bios      |$ISO         |desktop                   |-m 512M -M q35 -device qemu-xhci -drive id=us,if=none,format=raw,snapshot=on,file=WINDISK -device usb-storage,drive=us"
"nvme-garbage       |$ISO          |desktop                   |-m 256M -M q35 -drive id=nv,if=none,format=raw,snapshot=on,file=$OUT/disk-garbage.img -device nvme,serial=G,drive=nv"
"usb-disk-garbage   |$ISO          |desktop                   |-m 256M -M q35 -device qemu-xhci -drive id=us,if=none,format=raw,snapshot=on,file=$OUT/disk-garbage.img -device usb-storage,drive=us"
"usb-only-bios      |$ISO          |desktop                   |-m 512M -M q35,i8042=off -device qemu-xhci -device usb-kbd,usb_version=1 -device usb-mouse,usb_version=1"
"usb-nec-and-ps2    |$ISO          |desktop                   |-m 512M -device nec-usb-xhci -device usb-kbd -device usb-tablet"
"nic-none           |$ISO          |desktop                   |-m 256M -nic none"
"nic-rtl8139        |$ISO          |desktop                   |-m 256M -nic user,model=rtl8139"
"nic-two-smp-4      |$ISO          |desktop                   |-m 256M -smp 4 -nic user,model=e1000-82545em -nic user,model=e1000e"
"nic-e1000e-uefi    |$ISO          |desktop                   |-m 256M -nic user,model=e1000e -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"disk-empty         |$ISO          |desktop                   |-m 256M DISK:disk-empty.img"
"disk-garbage       |$ISO          |desktop                   |-m 256M DISK:disk-garbage.img"
"disk-gpt           |$ISO          |desktop                   |-m 256M DISK:disk-gpt.img"
"disk-bad-mbr       |$ISO          |desktop                   |-m 256M DISK:disk-badmbr.img"
"hda-ich6-duplex    |$ISO          |desktop                   |-m 256M -audiodev none,id=a -device intel-hda -device hda-duplex,audiodev=a"
"hda-q35-micro-uefi |$ISO          |desktop                   |-m 512M -M q35 -smp 4 -audiodev none,id=a -device ich9-intel-hda -device hda-micro,audiodev=a -drive if=pflash,format=raw,readonly=on,file=$OVMF"
"hda-no-codec       |$ISO          |desktop                   |-m 256M -M q35 -device ich9-intel-hda"
"hda-two-cards      |$ISO          |desktop                   |-m 256M -audiodev none,id=a -device intel-hda,id=h1 -device hda-output,bus=h1.0,audiodev=a -device ich9-intel-hda,id=h2 -device hda-micro,bus=h2.0,audiodev=a"
"console-entry      |$ISO_CONSOLE  |console:boot menu asked   |-m 256M"
"desktop-missing    |$ISO_NODESKTOP|console:not on the boot disk|-m 256M"
"rescue-initk-off   |$ISO_RESCUE   |rescue:initk=off          |-m 256M"
)

# --- running one case -------------------------------------------------------
trim() { local s="$1"; s="${s#"${s%%[![:space:]]*}"}"; echo "${s%"${s##*[![:space:]]}"}"; }

# run_case LINE -> prints "PASS name ..." or "FAIL name: why"; logs to $OUT
run_case() {
    IFS='|' read -r name iso expect args <<< "$1"
    name=$(trim "$name"); iso=$(trim "$iso"); expect=$(trim "$expect"); args=$(trim "$args")
    if [[ "$args" == *DISK:* ]]; then
        local file="${args##*DISK:}"
        args="${args%%DISK:*}$(disk "$OUT/$file")"
    fi
    args="${args//WINDISK/$WINDISK}"
    local log="$OUT/$name.log"
    rm -f "$log"
    # shellcheck disable=SC2086  # $args is a list of arguments on purpose
    # -boot d: start from the CD even when a disk is attached (some of our
    # disks carry a boot signature but no boot code).
    qemu-system-x86_64 "${ACCEL[@]}" -cdrom "$iso" -boot d -display none -no-reboot \
        -serial "file:$log" -monitor none $args >/dev/null 2>"$OUT/$name.qemu.txt" &
    local qemu=$!

    local verdict="" started=$SECONDS settled_at=0
    while [ -z "$verdict" ]; do
        sleep 1
        if ! kill -0 "$qemu" 2>/dev/null; then
            verdict="FAIL: the machine stopped (reset or QEMU error: $(head -c 200 "$OUT/$name.qemu.txt"))"
            break
        fi
        [ -f "$log" ] || continue
        if grep -q "KERNEL CRASH" "$log"; then
            verdict="FAIL: kernel crash - $(grep -m1 -A2 'KERNEL CRASH' "$log" | tr '\n' ' ')"
        elif ! grep -q "Boot complete in" "$log"; then
            [ $((SECONDS - started)) -ge "$TIMEOUT" ] && verdict="FAIL: the boot did not finish in ${TIMEOUT}s"
        elif [ "$expect" = desktop ]; then
            if grep -q "Session: console" "$log"; then
                verdict="FAIL: console instead of the desktop - $(grep -m1 'Session: console' "$log")"
            elif grep -Eq "$SESSION_BROKEN" "$log"; then
                verdict="FAIL: $(grep -m1 -E "$SESSION_BROKEN" "$log")"
            elif grep -q "Graphics: screen lent to 'login'" "$log"; then
                [ "$settled_at" = 0 ] && settled_at=$((SECONDS + SETTLE_SECONDS))
                [ "$SECONDS" -ge "$settled_at" ] && verdict="PASS"
            elif [ $((SECONDS - started)) -ge "$TIMEOUT" ]; then
                verdict="FAIL: the login screen did not take the screen in ${TIMEOUT}s"
            fi
        elif [[ "$expect" == rescue:* ]]; then
            local reason="${expect#rescue:}"
            if grep -q "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log"; then
                if ! grep "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" | grep -q "$reason"; then
                    verdict="FAIL: wrong reason - $(grep -m1 'Rescue: THE RESCUE' "$log")"
                elif grep -q "login:" "$log"; then
                    verdict="PASS"
                elif [ $((SECONDS - started)) -ge "$TIMEOUT" ]; then
                    verdict="FAIL: the rescue console showed no login prompt in ${TIMEOUT}s"
                fi
            elif grep -Eq "Session: login screen started|initk: " "$log"; then
                verdict="FAIL: services or the login screen started, expected the rescue console"
            elif [ $((SECONDS - started)) -ge "$TIMEOUT" ]; then
                verdict="FAIL: no rescue console in ${TIMEOUT}s"
            fi
        else
            local reason="${expect#console:}"
            if grep -q "Session: console" "$log"; then
                if grep "Session: console" "$log" | grep -q "$reason"; then
                    verdict="PASS"
                else
                    verdict="FAIL: wrong reason - $(grep -m1 'Session: console' "$log")"
                fi
            elif grep -q "Session: login screen started" "$log"; then
                verdict="FAIL: started the login screen, expected the console ($reason)"
            elif [ $((SECONDS - started)) -ge "$TIMEOUT" ]; then
                verdict="FAIL: no session decision in ${TIMEOUT}s"
            fi
        fi
    done
    # DHCP can finish a second or two after a quick (console) boot was
    # judged: give it up to 15 s before the machine is stopped.
    if [ "$verdict" = PASS ] && [[ "$args" != *"-nic none"* && "$args" != *rtl8139* ]]; then
        local dhcp_until=$((SECONDS + 15))
        while ! grep -q "IPv4 address 10.0.2.15" "$log" && [ "$SECONDS" -lt "$dhcp_until" ] &&
                kill -0 "$qemu" 2>/dev/null; do
            sleep 1
        done
    fi
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    # USB devices on the command line must have been found.
    if [ "$verdict" = PASS ]; then
        if [[ "$args" == *usb-kbd* ]] && ! grep -q "USB keyboard" "$log"; then
            verdict="FAIL: the USB keyboard was not found"
        elif [[ "$args" == *usb-mouse* ]] && ! grep -q "USB mouse" "$log"; then
            verdict="FAIL: the USB mouse was not found"
        elif [[ "$args" == *usb-storage* ]] && ! grep -q "USB disk: " "$log"; then
            verdict="FAIL: the USB disk was not found"
        fi
        # The network card QEMU gives every machine (an e1000 on "pc", an
        # e1000e on q35) must be found and get an address from QEMU's DHCP
        # server; none, or an unsupported one, must be reported as such.
        if [ "$verdict" = PASS ]; then
            if [[ "$args" == *"-nic none"* || "$args" == *rtl8139* ]]; then
                grep -q "No network adapter Kovalen can use" "$log" ||
                    verdict="FAIL: no report that there is no usable network adapter"
            elif ! grep -q "Network: Intel" "$log"; then
                verdict="FAIL: the network card was not found"
            elif ! grep -q "IPv4 address 10.0.2.15" "$log"; then
                verdict="FAIL: no address from DHCP"
            fi
        fi
        # Behind an IOMMU: isolation on, and no driver's DMA refused.
        if [ "$verdict" = PASS ] && [[ "$args" == *intel-iommu* ]]; then
            if ! grep -q "DMA isolation: on" "$log"; then
                verdict="FAIL: DMA isolation did not switch on"
            elif grep -q "IOMMU blocked a DMA\|IOMMU .*timed out" "$log"; then
                verdict="FAIL: $(grep -m1 'IOMMU blocked a DMA\|IOMMU .*timed out' "$log")"
            fi
        fi
        # The Windows-like disk: every partition mounted, wherever it is.
        if [ "$verdict" = PASS ] && [ "$HAVE_WINDISK" = 1 ] && [[ "$args" == *"$WINDISK"* ]]; then
            for dev in $([[ "$args" == *nvme* ]] && echo nvme0) \
                       $([[ "$args" == *usb-storage* ]] && echo usb0); do
                for fs in 'p1: FAT32' 'p2: NTFS' 'p3: exFAT'; do
                    grep -q "$dev$fs .* mounted at" "$log" ||
                        verdict="FAIL: $dev$fs was not mounted"
                done
            done
        fi
    fi

    # The facts worth a glance even when it passed: RAM, screen, problems.
    local boot_ms problems
    boot_ms=$(grep -m1 -o "Boot complete in [0-9]* ms" "$log" | grep -o "[0-9]*")
    problems=$(grep -cE "\[ WARN \]|\[FAILED\]" "$log")
    printf '%-4s %-16s boot %5s ms, %2s warning/failure line(s)%s\n' \
        "${verdict%%:*}" "$name" "${boot_ms:-?}" "$problems" \
        "$([ "$verdict" = PASS ] || echo "  -- ${verdict#FAIL: }")"
}

# --- main -------------------------------------------------------------------
make_disks
make_windows_disk
SELECTED=()
if [ $# -gt 0 ]; then
    for want in "$@"; do
        for c in "${CASES[@]}"; do
            [ "$(trim "${c%%|*}")" = "$want" ] && SELECTED+=("$c")
        done
    done
    [ ${#SELECTED[@]} -eq 0 ] && { echo "error: no such case(s): $*" >&2; exit 2; }
else
    SELECTED=("${CASES[@]}")
fi

echo "==> Booting ${#SELECTED[@]} machine(s), $JOBS at a time$([ ${#ACCEL[@]} -eq 0 ] && echo ' (no KVM: slow)')"
RESULTS="$OUT/results.txt"
: > "$RESULTS"
running=0
for c in "${SELECTED[@]}"; do
    run_case "$c" | tee -a "$RESULTS" &
    running=$((running + 1))
    if [ "$running" -ge "$JOBS" ]; then
        wait -n
        running=$((running - 1))
    fi
done
wait

failed=$(grep -c "^FAIL" "$RESULTS")
passed=$(grep -c "^PASS" "$RESULTS")
echo
if [ "$failed" -eq 0 ]; then
    echo "==> ALL ${passed} MACHINES PASSED (logs in $OUT/)"
    exit 0
fi
echo "==> ${failed} of $((passed + failed)) MACHINES FAILED (logs in $OUT/)"
exit 1
