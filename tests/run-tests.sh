#!/usr/bin/env bash
# =============================================================================
# run-tests.sh - boot the test ISO in QEMU and report the result.
#
# How the kernel tells us the result: QEMU's "isa-debug-exit" device sits on
# I/O port 0xF4. When the kernel writes a value V there, QEMU exits with the
# status (V << 1) | 1. Our kernel writes 0x10 for "all passed" (status 33)
# and 0x11 for "something failed" (status 35). Anything else means the
# kernel crashed, hung, or reset before finishing.
#
# Two SATA disks are attached, so the storage code is tested on "hardware":
#   build/test-disk.img     64 MiB, an MBR partition formatted FAT32 BY THE
#                           HOST (mkfs.fat) and holding HELLO.TXT. The kernel
#                           must mount it at /disk, read the file and write
#                           one; afterwards the host's fsck.fat checks the
#                           volume is still consistent - i.e. what we write
#                           is what Windows and Linux expect.
#   build/test-scratch.img  48 MiB, marked "LEARNOS-SCRATCH-DISK" in sector
#                           0: the AHCI tests may overwrite it.
# And a disk shaped like a Windows laptop's (tests/make-test-disk.sh), as
# an NVMe SSD and again as a USB disk:
#   build/test-windows-disk.img  GPT with FAT32, NTFS and exFAT partitions
#                           full of files the kernel must read back exactly.
# Without mkfs.fat/mcopy (package dosfstools, mtools) the first disk is
# left out and those checks are skipped.
#
# And a network card: an Intel e1000 with a fixed MAC address on QEMU's
# "user mode" network (a DHCP server and a gateway at 10.0.2.2 that
# answers pings, all inside QEMU - nothing leaves this machine). The
# network tests (src/net/net_test.c) check the MAC, the link, DHCP, ping.
#
# Usage: tests/run-tests.sh path/to/learnos-test.iso
# =============================================================================
set -u

ISO="${1:?usage: run-tests.sh ISO}"
LOG="build/test-serial.log"
TIMEOUT_SECONDS=180
HOST_DISK="build/test-disk.img"
SCRATCH_DISK="build/test-scratch.img"
PART_START=2048                     # sectors: the partition starts at 1 MiB

if ! command -v qemu-system-x86_64 >/dev/null 2>&1; then
    echo "error: qemu-system-x86_64 is not installed (try: sudo apt install qemu-system-x86)" >&2
    exit 2
fi

# Use hardware acceleration if this machine supports it; it is much faster.
ACCEL=()
EXTRA_QEMU_ARGS=()
# Set TEST_UEFI=1 to boot with UEFI firmware instead of BIOS.
# Set TEST_CPU=max to test with a CPU model that has SMEP/SMAP (no KVM).
# Set TEST_SMP=N to give the machine N processors (default 1). Without KVM
# QEMU then runs one host thread per processor ("multi-threaded TCG"), so
# the processors really run at the same time, as on hardware.
if [ "${TEST_UEFI:-0}" = 1 ]; then
    EXTRA_QEMU_ARGS=(-drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}")
fi
if [ -w /dev/kvm ]; then
    ACCEL=(-enable-kvm -cpu host)
elif [ -n "${TEST_CPU:-}" ]; then
    # E.g. TEST_CPU=max: a software CPU with every feature QEMU knows,
    # including SMEP and SMAP, so the kernel's use of them is tested too.
    ACCEL=(-cpu "${TEST_CPU}")
fi

if [ -n "${TEST_SMP:-}" ]; then
    EXTRA_QEMU_ARGS+=(-smp "${TEST_SMP}")
    if [ ! -w /dev/kvm ]; then
        EXTRA_QEMU_ARGS+=(-accel tcg,thread=multi)
    fi
fi

# --- the disks ----------------------------------------------------------------
MKFS="$(command -v mkfs.fat || command -v /sbin/mkfs.fat || command -v /usr/sbin/mkfs.fat || true)"
FSCK="$(command -v fsck.fat || command -v /sbin/fsck.fat || command -v /usr/sbin/fsck.fat || true)"
DISK_ARGS=(-device ahci,id=ahci)
HAVE_HOST_DISK=0
if [ -n "${MKFS}" ] && command -v mcopy >/dev/null 2>&1; then
    rm -f "${HOST_DISK}" "${HOST_DISK}.part"
    truncate -s 64M "${HOST_DISK}"
    # One partition, type 0x0C (FAT32 LBA), from 1 MiB to the end.
    printf 'label: dos\nstart=%d, type=c\n' "${PART_START}" | \
        sfdisk --quiet "${HOST_DISK}" >/dev/null 2>&1 || \
        python3 - "${HOST_DISK}" "${PART_START}" <<'PY'
import struct, sys
path, start = sys.argv[1], int(sys.argv[2])
with open(path, 'r+b') as f:
    f.seek(0, 2); sectors = f.tell() // 512
    entry = bytes([0, 0, 0, 0, 0x0C, 0, 0, 0]) + struct.pack('<II', start, sectors - start)
    f.seek(446); f.write(entry); f.seek(510); f.write(b'\x55\xaa')
PY
    PART_SECTORS=$(( 64 * 2048 - PART_START ))
    "${MKFS}" -F 32 -S 512 -s 1 -n HOSTFAT --offset "${PART_START}" "${HOST_DISK}" \
        $(( PART_SECTORS / 2 )) >/dev/null
    printf 'hello from the host\n' > build/hello.txt
    MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" build/hello.txt ::/HELLO.TXT
    DISK_ARGS+=(-drive "file=${HOST_DISK},if=none,id=hostdisk,format=raw"
                -device ide-hd,drive=hostdisk,bus=ahci.0,serial=HOSTDISK)
    HAVE_HOST_DISK=1
else
    echo "note: mkfs.fat or mcopy not found; skipping the host-made FAT32 disk" >&2
fi
rm -f "${SCRATCH_DISK}"
truncate -s 48M "${SCRATCH_DISK}"
printf 'LEARNOS-SCRATCH-DISK' | dd of="${SCRATCH_DISK}" conv=notrunc status=none
DISK_ARGS+=(-drive "file=${SCRATCH_DISK},if=none,id=scratch,format=raw"
            -device ide-hd,drive=scratch,bus=ahci.1,serial=SCRATCH)

# A laptop-like NVMe SSD with Windows' file systems (NTFS, exFAT), made by
# tests/make-test-disk.sh; the kernel must read every file on it back. Made
# once (it needs FUSE), and attached read-only: the kernel must not write.
WINDOWS_DISK="build/test-windows-disk.img"
if [ ! -s "${WINDOWS_DISK}" ] && command -v mkntfs >/dev/null 2>&1 && \
        command -v ntfs-3g >/dev/null 2>&1 && command -v mkfs.exfat >/dev/null 2>&1; then
    tests/make-test-disk.sh "${WINDOWS_DISK}.new" >/dev/null 2>&1 && \
        mv "${WINDOWS_DISK}.new" "${WINDOWS_DISK}" || rm -f "${WINDOWS_DISK}.new"
fi
if [ -s "${WINDOWS_DISK}" ]; then
    # Twice: as an NVMe SSD and as a USB disk (an external drive).
    DISK_ARGS+=(-drive "file=${WINDOWS_DISK},if=none,id=windisk,format=raw,readonly=on"
                -device nvme,drive=windisk,serial=WINDISK
                -drive "file=${WINDOWS_DISK},if=none,id=usbdisk,format=raw,readonly=on"
                -device qemu-xhci,id=xhci -device usb-storage,drive=usbdisk,bus=xhci.0)
fi
# A USB stick the kernel writes to (the test boot has "usbdisk=rw"): FAT32
# without a partition table, like many sticks. Checked by the host after.
USB_FAT="build/test-usb-fat.img"
HAVE_USB_FAT=0
if [ -n "${MKFS}" ] && command -v mtype >/dev/null 2>&1; then
    rm -f "${USB_FAT}"
    truncate -s 48M "${USB_FAT}"
    "${MKFS}" -F 32 -n USBRW "${USB_FAT}" >/dev/null
    [ -s "${WINDOWS_DISK}" ] || DISK_ARGS+=(-device qemu-xhci,id=xhci)
    DISK_ARGS+=(-drive "file=${USB_FAT},if=none,id=usbfat,format=raw"
                -device usb-storage,drive=usbfat,bus=xhci.0)
    HAVE_USB_FAT=1
fi
if [ ! -s "${WINDOWS_DISK}" ]; then
    echo "note: no NTFS/exFAT test disk (needs mkntfs, ntfs-3g, mkfs.exfat); skipping it" >&2
fi

# A sound card: an HD Audio controller with a line-out/line-in codec, its
# sound going nowhere (-audiodev none). The audio tests check the driver
# finds it and plays through it; without it they check "no sound device".
AUDIO_ARGS=()
if qemu-system-x86_64 -device help 2>/dev/null | grep -q '"intel-hda"'; then
    AUDIO_ARGS=(-audiodev none,id=snd -device intel-hda -device hda-duplex,audiodev=snd)
else
    echo "note: this QEMU has no intel-hda; the sound tests run without a device" >&2
fi

timeout "${TIMEOUT_SECONDS}" qemu-system-x86_64 \
    -M pc -m 256M "${ACCEL[@]}" "${EXTRA_QEMU_ARGS[@]}" \
    -netdev user,id=net0 -device e1000,netdev=net0,mac=52:54:00:12:34:56 \
    -cdrom "${ISO}" -boot d "${DISK_ARGS[@]}" "${AUDIO_ARGS[@]}" \
    -display none \
    -serial "file:${LOG}" \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
    -no-reboot
STATUS=$?

# Show the kernel's test output.
cat "${LOG}"
echo

# The host's verdict on the FAT32 volume the kernel wrote to.
if [ "${STATUS}" = 33 ] && [ "${HAVE_HOST_DISK}" = 1 ]; then
    dd if="${HOST_DISK}" of="${HOST_DISK}.part" bs=512 skip="${PART_START}" status=none
    if [ -n "${FSCK}" ] && ! "${FSCK}" -n "${HOST_DISK}.part" >build/test-fsck.log 2>&1; then
        cat build/test-fsck.log
        echo "==> THE HOST'S fsck.fat FOUND ERRORS on the disk the kernel wrote to" >&2
        exit 1
    fi
    if ! MTOOLS_SKIP_CHECK=1 mtype -i "${HOST_DISK}.part" "::/From LearnOS/Test Result.txt" \
            2>/dev/null | grep -q "written by the LearnOS kernel tests"; then
        echo "==> the file the kernel wrote is missing or wrong on the host side" >&2
        exit 1
    fi
    echo "==> host check: fsck.fat finds the volume clean; the kernel's file reads back"
    rm -f "${HOST_DISK}.part"
fi

# The host's verdict on the USB stick the kernel wrote to.
if [ "${STATUS}" = 33 ] && [ "${HAVE_USB_FAT}" = 1 ]; then
    if [ -n "${FSCK}" ] && ! "${FSCK}" -n "${USB_FAT}" >build/test-fsck.log 2>&1; then
        cat build/test-fsck.log
        echo "==> THE HOST'S fsck.fat FOUND ERRORS on the USB stick the kernel wrote to" >&2
        exit 1
    fi
    if ! MTOOLS_SKIP_CHECK=1 mtype -i "${USB_FAT}" "::/From LearnOS/usb.bin" 2>/dev/null |
            cmp -s - <(python3 -c "
import sys
sys.stdout.buffer.write(bytes((i * 7 + i // 251) & 255 for i in range(300000)))"); then
        echo "==> the file the kernel wrote to the USB stick is missing or wrong" >&2
        exit 1
    fi
    echo "==> host check: the USB stick is clean and the kernel's 300 KB file reads back"
fi

case "${STATUS}" in
    33)  echo "==> ALL KERNEL TESTS PASSED"; exit 0 ;;
    35)  echo "==> KERNEL TESTS FAILED" >&2; exit 1 ;;
    124) echo "==> TIMEOUT: the kernel did not finish within ${TIMEOUT_SECONDS}s (hang?)" >&2; exit 1 ;;
    *)   echo "==> KERNEL CRASHED OR RESET (QEMU exit status ${STATUS})" >&2; exit 1 ;;
esac
