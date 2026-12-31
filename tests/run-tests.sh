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
#   build/test-disk.img     768 MiB, an MBR partition formatted FAT32 BY THE
#                           HOST (mkfs.fat) and holding HELLO.TXT. The kernel
#                           must mount it at /disk, read the file and write
#                           one; afterwards the host's fsck.fat checks the
#                           volume is still consistent - i.e. what we write
#                           is what Windows and Linux expect.
#   build/test-scratch.img  48 MiB, marked "KOVALEN-SCRATCH-DISK" in sector
#                           0: the AHCI tests may overwrite it.
# Two more blank SATA disks are given partition tables by the kernel's disk
# manager and checked by the host afterwards (see "the disk manager" below).
# And a disk shaped like a Windows laptop's (tests/make-test-disk.sh), as
# an NVMe SSD and again as a USB disk:
#   build/test-windows-disk.img  GPT with FAT32, NTFS and exFAT partitions
#                           full of files the kernel must read back exactly.
# And a SATA disk with Linux's volumes (tests/make-ext4-disk.sh: ext4, an
# older ext4, ext2, ext4 with 1 KiB blocks), a fresh copy each run: the
# kernel reads every file, then writes to the ext4 ones; afterwards e2fsck
# must find all four clean and debugfs must read back what was written.
# Two USB sticks the kernel writes to (the test boot has "usbdisk=rw"): a
# FAT32 one, checked after with fsck.fat and mtype, and an exFAT one (5 GiB,
# sparse, made by mkfs.exfat) checked with fsck.exfat and
# tests/exfat-read.py - including a file of more than 4 GiB.
# Without mkfs.fat/mcopy (package dosfstools, mtools) the first disk is
# left out and those checks are skipped.
#
# And a network card: an Intel e1000 with a fixed MAC address on QEMU's
# "user mode" network (a DHCP server and a gateway at 10.0.2.2 that
# answers pings, all inside QEMU - nothing leaves this machine). The
# network tests (src/net/net_test.c) check the MAC, the link, DHCP, ping.
# tests/net-host.py adds real servers on this machine for the network
# tools to talk to (src/net/e2e_test.c): HTTP, DNS, and two forwarded
# ports into the guest.
#
# Usage: tests/run-tests.sh path/to/kovalen-test.iso
# =============================================================================
set -u

ISO="${1:?usage: run-tests.sh ISO}"
LOG="build/test-serial.log"
# A hang guard, not a time budget: the plain pass (757 tests without KVM)
# takes about 320 s, so 300 s cut a healthy run off (December 2026). With
# 834 tests a quiet run takes 407 s and one beside busy builds passed 442 s,
# so 450 s cut it off again: 700 s kept a hang guard with room to spare.
# After G6 (1121 tests) a full pass passed 700 s at test 1109: 900 s.
# At TK6 (1297 tests; the toolkit's desktop and golden-picture tests are
# long without KVM) a full pass passed 900 s at test 840: 1500 s.
# At G8d stage 4 (1398 tests: every command program's self-test) a full
# pass was at test 1008 after 1100 s: 2100 s.
TIMEOUT_SECONDS="${TEST_TIMEOUT:-2100}"  # TEST_TIMEOUT=2800 for slow runs (TEST_SMP=4)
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
# Set TEST_KAPPS="FILE.kapp ..." to put apps of other repositories on the
# host disk (Kovalen/extapps) for the app test runner (docs/APPS-SDK.md).
# Set TEST_MEM=SIZE (QEMU's -m, default 256M) for more RAM: e.g. TEST_SMP=12
# TEST_MEM=2G decodes HEVC with as many FFmpeg threads as the Legion (K347).
if [ "${TEST_UEFI:-0}" = 1 ]; then
    EXTRA_QEMU_ARGS=(-drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}")
fi
# Set TEST_IOMMU=1 for the same run behind an IOMMU: a q35 machine (the
# chipset with PCI Express; the old "pc" one can't have an IOMMU) with an
# Intel VT-d unit in front of every device, so every driver's DMA goes
# through the kernel's IOMMU page tables (src/drivers/iommu/). The unit
# must come before the devices it guards. QEMU's "edu" teaching device is
# added too: a device no driver claims, which the isolation test
# (iommu_test.c) tells to write where it may not. Its default DMA address
# mask is 28 bits; ours is all 64. It goes in LAST, so every other device
# keeps the slot it has without it. In this layout the polled NVMe SSD
# shares IRQ 10 with the chipset's AHCI controller, which uses it: the
# shared-line case of K66. A polled device must keep its legacy interrupt
# off (pci_enable), or nobody claims its interrupts and the kernel masks
# the line under the AHCI disks; the check at the end fails on that.
# The IOMMU also remaps interrupts in this run (intremap=on, K60): every
# message interrupt goes through its remapping table, and pci_msi_test.c
# provokes a refused one. TEST_IOMMU_OPTIONS replaces those options
# (empty: an IOMMU that only translates DMA, as before).
# The edu device is in the plain run too (last, so nothing moves): the
# message-interrupt tests (pci_msi_test.c) program its MSI by hand.
# Behind the IOMMU a second display function is added too, after edu
# (secondary-vga: class 0x0380, no driver, not the boot picture), like
# the Legion's NVIDIA GPU beside the integrated one: only the display the
# screen is drawn through keeps pass-through, the other is blocked
# (K1055, iommu_test.c).
# Set TEST_MACHINE to choose the machine yourself (default: pc).
MACHINE="${TEST_MACHINE:-pc}"
IOMMU_ARGS=()
DISPLAY2_ARGS=()
EDU_ARGS=(-device edu,dma_mask=0xffffffffffffffff)
IOMMU_OPTIONS="${TEST_IOMMU_OPTIONS-intremap=on}"
if [ "${TEST_IOMMU:-0}" = 1 ]; then
    MACHINE="${TEST_MACHINE:-q35}"
    IOMMU_ARGS=(-device "intel-iommu${IOMMU_OPTIONS:+,${IOMMU_OPTIONS}}")
    DISPLAY2_ARGS=(-device secondary-vga)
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
# Set TEST_MONITOR=PATH for QEMU's monitor on a Unix socket there, e.g. to
# take a screenshot during a test (`screendump FILE.ppm`; docs/RUST.md
# section 8 does so for the Rust window test).
if [ -n "${TEST_MONITOR:-}" ]; then
    EXTRA_QEMU_ARGS+=(-monitor "unix:${TEST_MONITOR},server,nowait")
fi

# --- the sound card's line in ------------------------------------------------
# The microphone tests (src/drivers/audio/capture_test.c) record from
# hda-duplex's line in (a second codec beside the one that plays, below). When this QEMU has its ALSA backend and the host
# has libasound, the line in hears a 1 kHz tone: ALSA's "file" plugin
# (built into libasound) reads it from a FIFO that tests/mic-tone.py keeps
# full, over a "null" capture device - no sound card needed. The guest
# learns it from Kovalen/mic-tone on the host disk and then checks the
# recording is that tone. Without it the line in records silence at the
# real rate (-audiodev none), and the tone test says it was skipped.
# TEST_MIC_TONE=0 leaves the tone out (the line in on "none" too).
MIC_TONE=0
MIC_TONE_PID=""
MIC_TONE_FIFO="build/test-mic-tone.fifo"
MIC_TONE_CONF="build/test-mic-tone.asoundrc"
if [ "${TEST_MIC_TONE:-1}" != 0 ] &&
   qemu-system-x86_64 -device help 2>/dev/null | grep -q '"intel-hda"' &&
   qemu-system-x86_64 -audiodev help 2>/dev/null | grep -qx 'alsa' &&
   python3 -c "import ctypes; ctypes.CDLL('libasound.so.2')" 2>/dev/null; then
    rm -f "${MIC_TONE_FIFO}"
    if mkfifo "${MIC_TONE_FIFO}"; then
        printf 'pcm.kovalentone {\n    type file\n    slave.pcm { type null }\n    file "/dev/null"\n    infile "%s"\n    format "raw"\n}\npcm.kovalennull { type null }\n' \
            "$(pwd)/${MIC_TONE_FIFO}" > "${MIC_TONE_CONF}"
        timeout "${TIMEOUT_SECONDS}" python3 tests/mic-tone.py "${MIC_TONE_FIFO}" &
        MIC_TONE_PID=$!
        MIC_TONE=1
    fi
fi
if [ "${MIC_TONE}" != 1 ]; then
    echo "note: no ALSA file input for QEMU's line in; the microphone tests record silence" >&2
fi

# --- the disks ----------------------------------------------------------------
MKFS="$(command -v mkfs.fat || command -v /sbin/mkfs.fat || command -v /usr/sbin/mkfs.fat || true)"
FSCK="$(command -v fsck.fat || command -v /sbin/fsck.fat || command -v /usr/sbin/fsck.fat || true)"
DISK_ARGS=(-device ahci,id=ahci)
HAVE_HOST_DISK=0
if [ -n "${MKFS}" ] && command -v mcopy >/dev/null 2>&1; then
    rm -f "${HOST_DISK}" "${HOST_DISK}.part"
    # 768 MiB: the fixtures (about 27 MiB), the golden pictures the apps
    # self-tests save in "Kovalen Golden" (63 MiB at TK6, about 212 MiB at
    # TK7 with every app on kui, about 465 MiB in December 2026) and the
    # tests' own work; 64 MiB ran out at TK6, 256 MiB at TK7, 512 MiB with
    # the Settings upgrade and the copy box's pictures (K935: the disk
    # filled at test 1080 and every later save failed). Sparse, so the host
    # pays only what is written. Kondensar's "no space" archive
    # (tests/make-kondensar-archives.py) must stay bigger than this disk.
    HOST_DISK_MB=768
    truncate -s "${HOST_DISK_MB}M" "${HOST_DISK}"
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
    PART_SECTORS=$(( HOST_DISK_MB * 2048 - PART_START ))
    "${MKFS}" -F 32 -S 512 -s 1 -n HOSTFAT --offset "${PART_START}" "${HOST_DISK}" \
        $(( PART_SECTORS / 2 )) >/dev/null
    printf 'hello from the host\n' > build/hello.txt
    MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" build/hello.txt ::/HELLO.TXT
    # Kondensar's test archives (tests/make-kondensar-archives.py, made by
    # the GNUmakefile before this runs) in Kovalen/kz. Boot never moves
    # the Kovalen folder; loose on the disk, the archives would go into
    # root's home, too big for the encrypted homes tests' 16 MiB disk
    # (src/proc/kondensar_test.c, src/session/vault_test.c).
    if [ -f build/kondensar-archives/.made ]; then
        MTOOLS_SKIP_CHECK=1 mmd -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen ::/Kovalen/kz
        MTOOLS_SKIP_CHECK=1 mcopy -s -i "${HOST_DISK}@@$(( PART_START * 512 ))" \
            build/kondensar-archives/src ::/Kovalen/kz/
        for f in build/kondensar-archives/*.zip build/kondensar-archives/*.tar \
                 build/kondensar-archives/*.gz build/kondensar-archives/*.tgz \
                 build/kondensar-archives/names.txt; do
            MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" "$f" \
                "::/Kovalen/kz/$(basename "$f")"
        done
    fi
    # The sample app and the hostile packages (tests/make-kapps.py) in
    # Kovalen/kapp, for the install tests (src/proc/kondensar_test.c).
    if [ -f build/kapps/.made ]; then
        MTOOLS_SKIP_CHECK=1 mmd -D s -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen \
            2>/dev/null || true
        MTOOLS_SKIP_CHECK=1 mmd -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen/kapp
        for f in build/kapps/*.kapp build/kapps/names.txt; do
            MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" "$f" \
                "::/Kovalen/kapp/$(basename "$f")"
        done
    fi
    # The video clips (tests/make-video-clips.py, made by the GNUmakefile
    # with this machine's ffmpeg) in Kovalen/av with their references and
    # the 1080p benchmark clip, their damaged copies in Kovalen/avbad, the
    # files in formats removed on purpose (K1164) in Kovalen/avremoved
    # (src/proc/avtest_test.c).
    if [ -f build/video-clips/.made ]; then
        MTOOLS_SKIP_CHECK=1 mmd -D s -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen \
            2>/dev/null || true
        MTOOLS_SKIP_CHECK=1 mmd -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen/av \
            ::/Kovalen/avbad
        MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" \
            build/video-clips/clips/* build/video-clips/bench.mp4 ::/Kovalen/av/
        MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" \
            build/video-clips/bad/* ::/Kovalen/avbad/
        if [ -n "$(ls -A build/video-clips/removed 2>/dev/null)" ]; then
            MTOOLS_SKIP_CHECK=1 mmd -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen/avremoved
            MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" \
                build/video-clips/removed/* ::/Kovalen/avremoved/
        fi
    fi
    # Apps of other repositories (docs/APPS-SDK.md): TEST_KAPPS="a.kapp
    # b.kapp" puts them in Kovalen/extapps, where the app test runner
    # (src/proc/app_selftest_test.c) installs them from. Not set: the
    # sample app (apps/hello-window), so every run checks the runner.
    if [ -z "${TEST_KAPPS+set}" ] && [ -f build/kapps/hello-window.kapp ]; then
        TEST_KAPPS=build/kapps/hello-window.kapp
    fi
    if [ -n "${TEST_KAPPS:-}" ]; then
        MTOOLS_SKIP_CHECK=1 mmd -D s -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen \
            2>/dev/null || true
        MTOOLS_SKIP_CHECK=1 mmd -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen/extapps
        for f in ${TEST_KAPPS}; do
            [ -f "$f" ] || { echo "error: TEST_KAPPS: no file $f" >&2; exit 1; }
            MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" "$f" \
                "::/Kovalen/extapps/$(basename "$f")"
        done
    fi
    if [ "${MIC_TONE}" = 1 ]; then
        printf '1000 Hz sine, amplitude 8000, on the line in\n' > build/mic-tone.txt
        MTOOLS_SKIP_CHECK=1 mmd -D s -i "${HOST_DISK}@@$(( PART_START * 512 ))" ::/Kovalen \
            2>/dev/null || true
        MTOOLS_SKIP_CHECK=1 mcopy -i "${HOST_DISK}@@$(( PART_START * 512 ))" build/mic-tone.txt \
            ::/Kovalen/mic-tone
    fi
    DISK_ARGS+=(-drive "file=${HOST_DISK},if=none,id=hostdisk,format=raw"
                -device ide-hd,drive=hostdisk,bus=ahci.0,serial=HOSTDISK)
    HAVE_HOST_DISK=1
else
    echo "note: mkfs.fat or mcopy not found; skipping the host-made FAT32 disk" >&2
fi
rm -f "${SCRATCH_DISK}"
truncate -s 48M "${SCRATCH_DISK}"
printf 'KOVALEN-SCRATCH-DISK' | dd of="${SCRATCH_DISK}" conv=notrunc status=none
DISK_ARGS+=(-drive "file=${SCRATCH_DISK},if=none,id=scratch,format=raw"
            -device ide-hd,drive=scratch,bus=ahci.1,serial=SCRATCH)

# The Foundation's stress test (src/proc/stress_test.c) wants a disk too
# big for the test machine's RAM: STRESS_DISK_MB=N adds an N MiB FAT32
# disk labelled STRESS (sparse on the host; deleted after the run).
STRESS_DISK="build/test-stress.img"
rm -f "${STRESS_DISK}"
if [ -n "${STRESS_DISK_MB:-}" ] && [ -n "${MKFS}" ]; then
    truncate -s "${STRESS_DISK_MB}M" "${STRESS_DISK}"
    printf 'label: dos\nstart=%d, type=c\n' "${PART_START}" | \
        sfdisk --quiet "${STRESS_DISK}" >/dev/null
    STRESS_SECTORS=$(( STRESS_DISK_MB * 2048 - PART_START ))
    "${MKFS}" -F 32 -S 512 -n STRESS --offset "${PART_START}" "${STRESS_DISK}" \
        $(( STRESS_SECTORS / 2 )) >/dev/null
    DISK_ARGS+=(-drive "file=${STRESS_DISK},if=none,id=stress,format=raw"
                -device ide-hd,drive=stress,bus=ahci.4,serial=STRESS)
    trap 'rm -f "${STRESS_DISK}"' EXIT
fi

# Two blank disks for the disk manager (src/fs/diskman_test.c): it gives
# the first a GPT, the second an MBR, with FAT32 volumes and a file in
# each; afterwards the host's sgdisk / sfdisk / fsck.fat / mtype judge them.
DISKMAN_GPT="build/test-diskman-gpt.img"
DISKMAN_MBR="build/test-diskman-mbr.img"
rm -f "${DISKMAN_GPT}" "${DISKMAN_MBR}"
truncate -s 300M "${DISKMAN_GPT}"
truncate -s 512M "${DISKMAN_MBR}"
printf 'KOVALEN-DISKMAN-GPT' | dd of="${DISKMAN_GPT}" conv=notrunc status=none
printf 'KOVALEN-DISKMAN-MBR' | dd of="${DISKMAN_MBR}" conv=notrunc status=none
DISK_ARGS+=(-drive "file=${DISKMAN_GPT},if=none,id=dmgpt,format=raw"
            -device ide-hd,drive=dmgpt,bus=ahci.2,serial=DISKMANGPT
            -drive "file=${DISKMAN_MBR},if=none,id=dmmbr,format=raw"
            -device ide-hd,drive=dmmbr,bus=ahci.3,serial=DISKMANMBR)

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
                -device qemu-xhci,id=xhci,p2=8,p3=8 -device usb-storage,drive=usbdisk,bus=xhci.0)
fi
# A USB stick the kernel writes to (the test boot has "usbdisk=rw"): FAT32
# without a partition table, like many sticks. Checked by the host after.
USB_FAT="build/test-usb-fat.img"
HAVE_USB_FAT=0
if [ -n "${MKFS}" ] && command -v mtype >/dev/null 2>&1; then
    rm -f "${USB_FAT}"
    truncate -s 48M "${USB_FAT}"
    "${MKFS}" -F 32 -n USBRW "${USB_FAT}" >/dev/null
    [ -s "${WINDOWS_DISK}" ] || DISK_ARGS+=(-device qemu-xhci,id=xhci,p2=8,p3=8)
    DISK_ARGS+=(-drive "file=${USB_FAT},if=none,id=usbfat,format=raw"
                -device usb-storage,drive=usbfat,bus=xhci.0)
    HAVE_USB_FAT=1
fi
# An exFAT stick the kernel repairs, then writes to (usbdisk=rw), made by Linux's
# mkfs.exfat: 5 GiB but sparse, so that a film of more than 4 GiB fits -
# the kernel makes one by truncate (DataLength past 32 bits, only a few
# sectors written). Checked by the host after: fsck.exfat (exfatprogs),
# and tests/exfat-read.py reads the files back.
USB_EXFAT="build/test-usb-exfat.img"
HAVE_USB_EXFAT=0
MKFS_EXFAT="$(command -v mkfs.exfat || command -v /sbin/mkfs.exfat || command -v /usr/sbin/mkfs.exfat || true)"
FSCK_EXFAT="$(command -v fsck.exfat || command -v /sbin/fsck.exfat || command -v /usr/sbin/fsck.exfat || true)"
if [ -n "${MKFS_EXFAT}" ] && [ -n "${FSCK_EXFAT}" ] && command -v python3 >/dev/null 2>&1; then
    rm -f "${USB_EXFAT}"
    truncate -s 5G "${USB_EXFAT}"
    "${MKFS_EXFAT}" -L USBEXFAT "${USB_EXFAT}" >/dev/null
    # Left as a power cut in the middle of a change would: marked dirty,
    # with clusters marked used that no file owns. It mounts read-only; the
    # kernel's `fsck ... repair` must make it clean and writable first
    # (foreign_fs_test.c), and the checks below see the result.
    python3 -I tests/exfat-read.py --damage "${USB_EXFAT}"
    [[ " ${DISK_ARGS[*]} " == *"qemu-xhci,id=xhci"* ]] || DISK_ARGS+=(-device qemu-xhci,id=xhci,p2=8,p3=8)
    DISK_ARGS+=(-drive "file=${USB_EXFAT},if=none,id=usbexfat,format=raw"
                -device usb-storage,drive=usbexfat,bus=xhci.0)
    HAVE_USB_EXFAT=1
else
    echo "note: mkfs.exfat or fsck.exfat (exfatprogs) not found; skipping the exFAT stick" >&2
fi
# A small stick with the older FATs (src/fs/fat1216_test.c), made by
# mkfs.fat: an MBR with a FAT12 partition (2 MiB, 512-byte clusters, a root
# directory of only 32 entries, label KT12) and a FAT16 one (9 MiB, 64 root
# entries, label KT16), each holding a few files from mtools - among them
# BIG.BIN, the 32-bit numbers 0, 1, 2... in 300 KiB, whose FAT12 chain
# runs through cluster 341, the entry that starts in one FAT sector and
# ends in the next. The kernel reads them, writes (usbdisk=rw), fills the
# root directory, checks, and unmounts; afterwards fsck.fat and mtype here
# must agree with what it wrote.
USB_FAT1216="build/test-usb-fat1216.img"
FAT12_START=2048; FAT12_SECTORS=4096
FAT16_START=6144; FAT16_SECTORS=18432
HAVE_USB_FAT1216=0
if [ -n "${MKFS}" ] && command -v mcopy >/dev/null 2>&1 && command -v mmd >/dev/null 2>&1 &&
   command -v sfdisk >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1; then
    rm -f "${USB_FAT1216}"
    truncate -s 12M "${USB_FAT1216}"
    printf 'label: dos\nstart=%d, size=%d, type=1\nstart=%d, size=%d, type=e\n' \
        "${FAT12_START}" "${FAT12_SECTORS}" "${FAT16_START}" "${FAT16_SECTORS}" |
        sfdisk --quiet "${USB_FAT1216}" >/dev/null 2>&1
    # (Quietly: it notes that the image is bigger than the partition.)
    "${MKFS}" -F 12 -S 512 -s 1 -r 32 -n KT12 --offset "${FAT12_START}" "${USB_FAT1216}" \
        $(( FAT12_SECTORS / 2 )) >/dev/null 2>&1
    "${MKFS}" -F 16 -S 512 -s 1 -r 64 -n KT16 --offset "${FAT16_START}" "${USB_FAT1216}" \
        $(( FAT16_SECTORS / 2 )) >/dev/null 2>&1
    python3 -c "
import sys
sys.stdout.buffer.write(b''.join(i.to_bytes(4, 'little') for i in range(300 * 1024 // 4)))" \
        > build/fat1216-big.bin
    for part in "12:${FAT12_START}" "16:${FAT16_START}"; do
        img="${USB_FAT1216}@@$(( ${part#*:} * 512 ))"
        printf 'hello from FAT%s\n' "${part%%:*}" > build/fat1216-hello.txt
        printf 'a long name on FAT%s\n' "${part%%:*}" > build/fat1216-long.txt
        MTOOLS_SKIP_CHECK=1 mcopy -i "${img}" build/fat1216-hello.txt ::/HELLO.TXT
        MTOOLS_SKIP_CHECK=1 mcopy -i "${img}" build/fat1216-big.bin ::/BIG.BIN
        MTOOLS_SKIP_CHECK=1 mmd -i "${img}" "::/Sub Folder"
        MTOOLS_SKIP_CHECK=1 mcopy -i "${img}" build/fat1216-long.txt \
            "::/Sub Folder/A long file name.txt"
    done
    rm -f build/fat1216-hello.txt build/fat1216-long.txt build/fat1216-big.bin
    [[ " ${DISK_ARGS[*]} " == *"qemu-xhci,id=xhci"* ]] || DISK_ARGS+=(-device qemu-xhci,id=xhci,p2=8,p3=8)
    DISK_ARGS+=(-drive "file=${USB_FAT1216},if=none,id=usbfat1216,format=raw"
                -device usb-storage,drive=usbfat1216,bus=xhci.0)
    HAVE_USB_FAT1216=1
else
    echo "note: mkfs.fat, mtools or sfdisk not found; skipping the FAT12/FAT16 stick" >&2
fi
# Behind the IOMMU, a USB mouse too: its reports arrive by DMA through
# an interrupt endpoint's ring, another kind of transfer that must work.
HAVE_USB_MOUSE=0
if [ "${TEST_IOMMU:-0}" = 1 ] && [[ " ${DISK_ARGS[*]} " == *"qemu-xhci,id=xhci"* ]]; then
    DISK_ARGS+=(-device usb-mouse,bus=xhci.0)
    HAVE_USB_MOUSE=1
fi
if [ ! -s "${WINDOWS_DISK}" ]; then
    echo "note: no NTFS/exFAT test disk (needs mkntfs, ntfs-3g, mkfs.exfat); skipping it" >&2
fi
# A SATA disk with Linux's file systems (ext4 as mkfs.ext4 makes it, an
# older ext4, ext2, ext4 with 1 KiB blocks), made by Linux's own tools in
# tests/make-ext4-disk.sh; the kernel must read every file back
# (src/fs/ext4_test.c), and then write to the ext4 ones. Made once (again
# when the script changes) and kept as Linux's tools left it; each run
# gets a fresh copy (build/test-ext4-run.img), checked after the run.
EXT4_DISK="build/test-ext4-disk.img"
EXT4_RUN="build/test-ext4-run.img"
HAVE_EXT4_DISK=0
if [ ! -s "${EXT4_DISK}" ] || [ tests/make-ext4-disk.sh -nt "${EXT4_DISK}" ]; then
    rm -f "${EXT4_DISK}" "${EXT4_DISK}.sha256"
    if command -v mke2fs >/dev/null 2>&1 || [ -x /sbin/mke2fs ] || [ -x /usr/sbin/mke2fs ]; then
        PATH="${PATH}:/sbin:/usr/sbin" tests/make-ext4-disk.sh "${EXT4_DISK}.new" >/dev/null 2>&1 && \
            sha256sum < "${EXT4_DISK}.new" > "${EXT4_DISK}.sha256" && \
            mv "${EXT4_DISK}.new" "${EXT4_DISK}" || rm -f "${EXT4_DISK}.new" "${EXT4_DISK}.sha256"
    fi
fi
if [ -s "${EXT4_DISK}" ] && [ -s "${EXT4_DISK}.sha256" ] &&
   cp --sparse=always "${EXT4_DISK}" "${EXT4_RUN}"; then
    DISK_ARGS+=(-drive "file=${EXT4_RUN},if=none,id=ext4disk,format=raw"
                -device ide-hd,drive=ext4disk,bus=ahci.5,serial=EXT4DISK)
    HAVE_EXT4_DISK=1
else
    echo "note: no ext4 test disk (needs mke2fs, debugfs, e2fsck, sgdisk); skipping it" >&2
fi

# A sound card: an HD Audio controller with a line-out/line-in codec, its
# sound going nowhere (-audiodev none). The audio tests check the driver
# finds it and plays through it; without it they check "no sound device".
AUDIO_ARGS=()
if qemu-system-x86_64 -device help 2>/dev/null | grep -q '"intel-hda"'; then
    AUDIO_ARGS=(-audiodev none,id=snd -device intel-hda -device hda-duplex,audiodev=snd)
    if [ "${MIC_TONE}" = 1 ]; then
        # Two codecs: playing stays on the timer-paced "none" back end
        # (ALSA's null device takes sound as fast as it comes, and the
        # playing clock tests measure the real rate), recording on ALSA.
        # The driver plays through the first of equal codecs (codec 0,
        # hda-output's line out) and records from the only line in.
        export ALSA_CONFIG_PATH="$(pwd)/${MIC_TONE_CONF}"
        AUDIO_ARGS=(-audiodev none,id=snd
                    -audiodev "alsa,id=mic,in.dev=kovalentone,out.dev=kovalennull,in.try-poll=off,in.buffer-length=10000,timer-period=10000"
                    -device intel-hda -device hda-output,audiodev=snd,cad=0
                    -device hda-duplex,audiodev=mic,cad=1)
    fi
else
    echo "note: this QEMU has no intel-hda; the sound tests run without a device" >&2
fi

# The network end-to-end test (src/net/e2e_test.c): tests/net-host.py
# serves HTTP and DNS on this machine's loopback (the guest reaches it as
# 10.0.2.2) and talks to the guest through two forwarded ports - to the
# guest's test port 5555 and to 8080, where the guest runs its httpd.
NET_HOST_PID=""
NET_HOST_LOG="build/test-net-host.log"
HOSTFWD=""
if command -v python3 >/dev/null 2>&1; then
    read -r CONTROL_PORT HTTPD_PORT < <(python3 -c "
import socket
s = [socket.socket() for _ in range(2)]
for x in s: x.bind(('127.0.0.1', 0))
print(*[x.getsockname()[1] for x in s])")
    HOSTFWD=",hostfwd=tcp:127.0.0.1:${CONTROL_PORT}-:5555,hostfwd=tcp:127.0.0.1:${HTTPD_PORT}-:8080"
    python3 tests/net-host.py --control "${CONTROL_PORT}" --httpd "${HTTPD_PORT}" \
        $([ -f build/tls-test/test-roots.pem ] && echo --tls-certs build/tls-test) \
        --timeout "${TIMEOUT_SECONDS}" > "${NET_HOST_LOG}" 2>&1 &
    NET_HOST_PID=$!
else
    echo "note: no python3; the network end-to-end test is skipped" >&2
fi

# The AML interpreter's test SSDT (tests/acpi/ktest-ssdt.asl): a fake
# battery, AC adapter, lid and EC for src/drivers/acpi/aml_test.c. QEMU
# adds it to the firmware's tables, under SeaBIOS and OVMF alike.
ACPI_TABLE_ARGS=(-acpitable file=tests/acpi/ktest-ssdt.aml)
# The HPET's comparators may send messages (FSB delivery), as a real
# chipset's do: the HPET NMI watchdog needs it (K371,
# src/drivers/sensors/hpet_nmi.c). QEMU's default is off.
HPET_ARGS=(-global hpet.msi=on)

timeout "${TIMEOUT_SECONDS}" qemu-system-x86_64 \
    -M "${MACHINE}" -m "${TEST_MEM:-256M}" "${IOMMU_ARGS[@]}" "${ACCEL[@]}" "${EXTRA_QEMU_ARGS[@]}" \
    "${ACPI_TABLE_ARGS[@]}" "${HPET_ARGS[@]}" \
    -netdev "user,id=net0${HOSTFWD}" -device e1000,netdev=net0,mac=52:54:00:12:34:56 \
    -cdrom "${ISO}" -boot d "${DISK_ARGS[@]}" "${AUDIO_ARGS[@]}" "${EDU_ARGS[@]}" \
    "${DISPLAY2_ARGS[@]}" -display none \
    -serial "file:${LOG}" \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
    -no-reboot
STATUS=$?
# The line in's tone writer (it would end by itself: no reader, no pipe).
if [ -n "${MIC_TONE_PID}" ]; then
    kill "${MIC_TONE_PID}" 2>/dev/null
    wait "${MIC_TONE_PID}" 2>/dev/null
    rm -f "${MIC_TONE_FIFO}"
fi

# Show the kernel's test output.
cat "${LOG}"
echo

# The ext4 volumes the kernel wrote to: e2fsck must find all four clean
# (Linux agrees with everything Kovalen wrote, the journal included), and
# debugfs must read back what the kernel's test made there
# (src/fs/ext4_test.c) - when that test ran (not every `make test-one`).
# The disk Linux's tools made stays as it was: only its copy is written.
if [ "${HAVE_EXT4_DISK}" = 1 ]; then
    if ! sha256sum < "${EXT4_DISK}" | cmp -s - "${EXT4_DISK}.sha256"; then
        rm -f "${EXT4_DISK}" "${EXT4_DISK}.sha256"
        echo "==> THE ext4 TEST DISK CHANGED: only its copy may be written" >&2
        exit 1
    fi
fi
if [ "${HAVE_EXT4_DISK}" = 1 ] && [ "${STATUS}" = 33 ]; then
    E2_PATH="${PATH}:/sbin:/usr/sbin"
    EXT4_BAD=0
    EXT4_WROTE=0
    dbg() { PATH="${E2_PATH}" debugfs -R "$1" "$2" 2>/dev/null; }
    for i in 1 2 3 4; do
        part="${EXT4_RUN}.p${i}"
        first=$(PATH="${E2_PATH}" sgdisk -i "${i}" "${EXT4_RUN}" | awk '/First sector/ {print $3}')
        last=$(PATH="${E2_PATH}" sgdisk -i "${i}" "${EXT4_RUN}" | awk '/Last sector/ {print $3}')
        dd if="${EXT4_RUN}" of="${part}" bs=512 skip="${first}" count=$(( last - first + 1 )) \
            conv=sparse status=none
        if ! PATH="${E2_PATH}" e2fsck -fn "${part}" > build/test-e2fsck.log 2>&1; then
            cat build/test-e2fsck.log
            echo "==> THE HOST'S e2fsck FOUND ERRORS on ext4 partition ${i} the kernel wrote to" >&2
            EXT4_BAD=1
        fi
        # (debugfs prints an inline file - deep.txt on Ext4Tiny - with the
        # rest of its 60 bytes as zeros; tr drops them.)
        if [ "$(dbg 'cat "/Kovalen wrote this/note.txt"' "${part}")" = "written by Kovalen's ext4 driver" ]; then
            EXT4_WROTE=$(( EXT4_WROTE + 1 ))
            if ! dbg 'cat "/Kovalen wrote this/pattern.bin"' "${part}" | cmp -s - <(python3 -c "
import sys
sys.stdout.buffer.write(bytes((i * 7 + i // 251) & 255 for i in range(65536)))") ||
               [ "$(dbg 'cat /hello.txt' "${part}")" != "$(printf 'Hello from Linux!\nand from Kovalen')" ] ||
               [ "$(dbg 'cat "/Kovalen wrote this/a/b/c/deep.txt"' "${part}" | tr -d '\0')" != "deep down" ] ||
               ! dbg 'ls /big-folder' "${part}" | grep -q 'entry-new.txt' ||
               ! dbg 'ls /big-folder' "${part}" | grep -q 'kovalen-1199.txt' ||
               dbg 'ls /big-folder' "${part}" | grep -q 'entry-0000.txt' ||
               ! dbg 'htree /big-folder' "${part}" | grep -q 'Root node dump' ||
               ! dbg 'stat /secret.txt' "${part}" | grep -q 'Mode: *0600'; then
                echo "==> what the kernel wrote to ext4 partition ${i} doesn't read back in Linux's debugfs" >&2
                EXT4_BAD=1
            fi
        fi
        rm -f "${part}"
    done
    [ "${EXT4_BAD}" = 1 ] && exit 1
    if [ "${EXT4_WROTE}" = 3 ]; then
        echo "==> host check: e2fsck finds the 4 Linux volumes clean; what the kernel wrote to the 3 ext4 ones reads back in debugfs"
    elif [ "${EXT4_WROTE}" = 0 ]; then
        echo "==> host check: e2fsck finds the 4 Linux volumes clean"
    else
        echo "==> the kernel wrote to only ${EXT4_WROTE} of the 3 ext4 volumes" >&2
        exit 1
    fi
fi

# The host's verdict on the FAT12/FAT16 stick, when the kernel's test of
# it ran (it leaves "From Kovalen/big.bin" on both and unmounts them; also
# in `make test-one KTEST=fat1216`): fsck.fat must find both volumes clean,
# their two FATs alike, and the kernel's 1 MiB file must read back.
if [ "${STATUS}" = 33 ] && [ "${HAVE_USB_FAT1216}" = 1 ]; then
    python3 -c "
import sys
sys.stdout.buffer.write(bytes((i * 7 + i // 509) & 255 for i in range(1 << 20)))" \
        > build/fat1216-expected.bin
    for part in "12:${FAT12_START}:${FAT12_SECTORS}" "16:${FAT16_START}:${FAT16_SECTORS}"; do
        bits=${part%%:*}; rest=${part#*:}
        dd if="${USB_FAT1216}" of="${USB_FAT1216}.part" bs=512 skip="${rest%%:*}" \
            count="${rest#*:}" status=none
        if ! MTOOLS_SKIP_CHECK=1 mtype -i "${USB_FAT1216}.part" "::/From Kovalen/big.bin" \
                > build/fat1216-written.bin 2>/dev/null; then
            continue                    # the test didn't run: nothing to check
        fi
        if [ -n "${FSCK}" ] && ! "${FSCK}" -n "${USB_FAT1216}.part" >build/test-fsck.log 2>&1; then
            cat build/test-fsck.log
            echo "==> THE HOST'S fsck.fat FOUND ERRORS on the FAT${bits} volume the kernel wrote to" >&2
            exit 1
        fi
        if ! cmp -s build/fat1216-written.bin build/fat1216-expected.bin; then
            echo "==> the file the kernel wrote to the FAT${bits} volume is wrong on the host side" >&2
            exit 1
        fi
        echo "==> host check: fsck.fat finds the FAT${bits} volume clean; the kernel's 1 MiB file reads back"
    done
    rm -f "${USB_FAT1216}.part" build/fat1216-expected.bin build/fat1216-written.bin
fi

# The apps' reference pictures (user/include/golden.h, PLAN.md TK1): the
# self-tests save every hashed picture in "Kovalen Golden" on the host
# disk; they are copied to build/golden/ with a PNG of each, for a person
# to look at. The hashes in the apps' sources are the reference; this only
# shows them.
if [ "${HAVE_HOST_DISK}" = 1 ] &&
   MTOOLS_SKIP_CHECK=1 mdir -i "${HOST_DISK}@@$(( PART_START * 512 ))" "::/Kovalen Golden" \
       >/dev/null 2>&1; then
    mkdir -p build/golden
    find build/golden -maxdepth 1 -type f \( -name '*.bmp' -o -name '*.png' \) -delete
    MTOOLS_SKIP_CHECK=1 mcopy -n -i "${HOST_DISK}@@$(( PART_START * 512 ))" \
        "::/Kovalen Golden/*" build/golden/ &&
        python3 tools/golden_png.py build/golden
fi

# The host's verdict on the archives Kovalen's kondensar made
# (src/proc/kondensar_test.c leaves them in "Kondensar Out" on the host
# disk; also in `make test-one KTEST=kondensar`): unzip -t, tar -tzf,
# gzip -t, and what they unpack must be the source tree again.
if [ "${STATUS}" = 33 ] && [ "${HAVE_HOST_DISK}" = 1 ] && [ -f build/kondensar-archives/.made ] &&
   MTOOLS_SKIP_CHECK=1 mdir -i "${HOST_DISK}@@$(( PART_START * 512 ))" "::/Kondensar Out" \
       >/dev/null 2>&1; then
    KZ_OUT=$(mktemp -d build/kondensar-out.XXXXXX)
    MTOOLS_SKIP_CHECK=1 mcopy -s -n -i "${HOST_DISK}@@$(( PART_START * 512 ))" \
        "::/Kondensar Out/*" "${KZ_OUT}/"
    if ! tests/host/kondensar-check.sh "${KZ_OUT}" build/kondensar-archives/src; then
        echo "==> THE HOST'S TOOLS REFUSE AN ARCHIVE KOVALEN'S kondensar MADE" >&2
        exit 1
    fi
    rm -r "${KZ_OUT}"
fi

# `make test-one` runs a few tests only (ONE_TEST=1): the host's checks of
# what the whole run does (the network, the disks) don't apply.
if [ "${ONE_TEST:-0}" = 1 ]; then
    [ -n "${NET_HOST_PID}" ] && kill "${NET_HOST_PID}" 2>/dev/null
    [ "${STATUS}" = 33 ] && { echo "==> THE CHOSEN KERNEL TESTS PASSED"; exit 0; }
    echo "==> KERNEL TESTS FAILED" >&2
    exit 1
fi

# The host's half of the network test: it must have finished, and passed.
if [ -n "${NET_HOST_PID}" ]; then
    for _ in $(seq 50); do kill -0 "${NET_HOST_PID}" 2>/dev/null || break; sleep 0.1; done
    kill "${NET_HOST_PID}" 2>/dev/null
    wait "${NET_HOST_PID}" 2>/dev/null
    NET_HOST_STATUS=$?
    cat "${NET_HOST_LOG}"
    if [ "${STATUS}" = 33 ] && [ "${NET_HOST_STATUS}" != 0 ]; then
        echo "==> THE NETWORK END-TO-END TEST FAILED on the host side (see above)" >&2
        exit 1
    fi
    [ "${STATUS}" = 33 ] && echo "==> host check: fetch, nslookup, a guest server and httpd all worked end to end"
fi

# The host's verdict on the FAT32 volume the kernel wrote to.
if [ "${STATUS}" = 33 ] && [ "${HAVE_HOST_DISK}" = 1 ]; then
    dd if="${HOST_DISK}" of="${HOST_DISK}.part" bs=512 skip="${PART_START}" status=none
    if [ -n "${FSCK}" ] && ! "${FSCK}" -n "${HOST_DISK}.part" >build/test-fsck.log 2>&1; then
        cat build/test-fsck.log
        echo "==> THE HOST'S fsck.fat FOUND ERRORS on the disk the kernel wrote to" >&2
        exit 1
    fi
    if ! MTOOLS_SKIP_CHECK=1 mtype -i "${HOST_DISK}.part" "::/From Kovalen/Test Result.txt" \
            2>/dev/null | grep -q "written by the Kovalen kernel tests"; then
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
    if ! MTOOLS_SKIP_CHECK=1 mtype -i "${USB_FAT}" "::/From Kovalen/usb.bin" 2>/dev/null |
            cmp -s - <(python3 -c "
import sys
sys.stdout.buffer.write(bytes((i * 7 + i // 251) & 255 for i in range(300000)))"); then
        echo "==> the file the kernel wrote to the USB stick is missing or wrong" >&2
        exit 1
    fi
    echo "==> host check: the USB stick is clean and the kernel's 300 KB file reads back"
fi

# The host's verdict on the exFAT stick the kernel wrote to: fsck.exfat must
# find it clean (and not marked dirty: the kernel unmounted it), and every
# file must read back - the film with its 64-bit size and its chain.
if [ "${STATUS}" = 33 ] && [ "${HAVE_USB_EXFAT}" = 1 ]; then
    if ! "${FSCK_EXFAT}" -n "${USB_EXFAT}" >build/test-fsck.log 2>&1; then
        cat build/test-fsck.log
        echo "==> THE HOST'S fsck.exfat FOUND ERRORS on the exFAT stick the kernel wrote to" >&2
        exit 1
    fi
    FLAGS="$(od -An -tu2 -j106 -N2 "${USB_EXFAT}" | tr -d ' ')"
    if [ $(( FLAGS & 2 )) != 0 ]; then
        echo "==> the exFAT stick is still marked dirty (VolumeFlags ${FLAGS})" >&2
        exit 1
    fi
    EXFAT_READ=(python3 -I tests/exfat-read.py)
    if ! "${EXFAT_READ[@]}" --bitmap "${USB_EXFAT}" >/dev/null; then
        echo "==> the exFAT stick's allocation bitmap disagrees with its files" >&2
        exit 1
    fi
    if ! "${EXFAT_READ[@]}" "${USB_EXFAT}" "From Kovalen/usb.bin" | cmp -s - <(python3 -c "
import sys
sys.stdout.buffer.write(bytes((i * 7 + i // 251) & 255 for i in range(300000)))"); then
        echo "==> the file the kernel wrote to the exFAT stick is missing or wrong" >&2
        exit 1
    fi
    # size, valid length, NoFatChain (0: a chain now), the first bytes
    FILM="$("${EXFAT_READ[@]}" --info "${USB_EXFAT}" "From Kovalen/film.mkv")"
    if [ "${FILM}" != "4295267296 14 0 48454144206f6620612066696c6d" ]; then
        echo "==> the 4 GiB film on the exFAT stick is not what the kernel made: ${FILM}" >&2
        exit 1
    fi
    if [ "$("${EXFAT_READ[@]}" "${USB_EXFAT}" "From Kovalen/after.txt")" != "written after the film" ] ||
       [ "$("${EXFAT_READ[@]}" "${USB_EXFAT}" "From Kovalen/Renamed été.txt")" != "renamed" ] ||
       "${EXFAT_READ[@]}" "${USB_EXFAT}" "doomed.bin" >/dev/null 2>&1; then
        echo "==> the renamed, added or deleted files on the exFAT stick are not as the kernel left them" >&2
        exit 1
    fi
    echo "==> host check: the kernel repaired the exFAT stick (dirty, lost clusters); fsck.exfat finds it clean; the kernel's files (one of 4 GiB) read back"
fi

# The host's verdict on the disks the Disks manager partitioned.
diskman_volume_ok() {      # image, start sector, sectors, label, text
    local part="${1}.part"
    dd if="$1" of="${part}" bs=512 skip="$2" count="$3" status=none
    if [ -n "${FSCK}" ] && ! "${FSCK}" -n "${part}" >build/test-fsck.log 2>&1; then
        cat build/test-fsck.log
        echo "==> THE HOST'S fsck.fat FOUND ERRORS on $1 (made by the disk manager)" >&2
        return 1
    fi
    if command -v mlabel >/dev/null 2>&1 &&
            ! MTOOLS_SKIP_CHECK=1 mlabel -i "${part}" -s :: 2>/dev/null | grep -q "$4"; then
        echo "==> the volume label on $1 is not $4" >&2
        return 1
    fi
    if command -v mtype >/dev/null 2>&1 &&
            ! MTOOLS_SKIP_CHECK=1 mtype -i "${part}" ::/HELLO.TXT 2>/dev/null | grep -q "$5"; then
        echo "==> the file written on $1 is missing or wrong on the host side" >&2
        return 1
    fi
    rm -f "${part}"
}
if [ "${STATUS}" = 33 ]; then
    if command -v sgdisk >/dev/null 2>&1; then
        if ! sgdisk -v "${DISKMAN_GPT}" 2>&1 | grep -q "No problems found"; then
            sgdisk -v "${DISKMAN_GPT}"
            echo "==> sgdisk FOUND PROBLEMS in the GPT the disk manager wrote" >&2
            exit 1
        fi
        # p1: 1 MiB, 200 MiB, basic data, named; p2: Linux data, 64 MiB.
        sgdisk -i 1 "${DISKMAN_GPT}" > build/test-sgdisk.log 2>&1
        sgdisk -i 2 "${DISKMAN_GPT}" >> build/test-sgdisk.log 2>&1
        if ! grep -q "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7" build/test-sgdisk.log ||
           ! grep -q "0FC63DAF-8483-4772-8E79-3D69D8477DE4" build/test-sgdisk.log ||
           ! grep -q "First sector: 2048 " build/test-sgdisk.log ||
           ! grep -q "Partition size: 409600 sectors" build/test-sgdisk.log ||
           ! grep -q "Partition name: 'Kovalen data'" build/test-sgdisk.log; then
            cat build/test-sgdisk.log
            echo "==> the GPT entries the disk manager wrote are not what sgdisk expects" >&2
            exit 1
        fi
        echo "==> host check: sgdisk finds the disk manager's GPT valid (both copies, CRCs)"
    fi
    if command -v sfdisk >/dev/null 2>&1; then
        LAYOUT="$(sfdisk -d "${DISKMAN_MBR}" 2>/dev/null)"
        if ! echo "${LAYOUT}" | grep -q "label: dos" ||
           ! echo "${LAYOUT}" | grep -Eq "start= *2048, size= *819200, type=c" ||
           ! echo "${LAYOUT}" | grep -Eq "start= *821248, size= *102400, type=c"; then
            echo "${LAYOUT}"
            echo "==> the MBR the disk manager wrote is not what sfdisk expects" >&2
            exit 1
        fi
        echo "==> host check: sfdisk reads the disk manager's MBR as written"
    fi
    diskman_volume_ok "${DISKMAN_GPT}" 2048 409600 KOVALENGPT "Disks manager (GPT)" || exit 1
    diskman_volume_ok "${DISKMAN_MBR}" 2048 819200 KOVALENMBR "Disks manager (MBR)" || exit 1
    echo "==> host check: fsck.fat finds both volumes clean (one grown); the files read back"
fi

# Behind the IOMMU: no driver's DMA may have been refused. The only
# refusals allowed are the edu device's ("Other device"), which the
# isolation test provokes on purpose; and no unit may have timed out.
if [ "${STATUS}" = 33 ] && [ "${TEST_IOMMU:-0}" = 1 ]; then
    if ! grep -aq "DMA isolation: on" "${LOG}"; then
        echo "==> the IOMMU run did not switch DMA isolation on" >&2
        exit 1
    fi
    if grep -a "IOMMU blocked a DMA\|IOMMU blocked an interrupt\|IOMMU .*timed out" "${LOG}" |
            grep -av "(Other device)"; then
        echo "==> THE IOMMU REFUSED A DRIVER'S DMA (or a unit stopped answering); see above" >&2
        exit 1
    fi
    if [ "${HAVE_USB_MOUSE}" = 1 ] && ! grep -aq "USB mouse: 0627:0001" "${LOG}"; then
        echo "==> the USB mouse was not set up behind the IOMMU" >&2
        exit 1
    fi
    if [[ ",${IOMMU_OPTIONS}," == *",intremap=on,"* ]]; then
        if ! grep -aq "Interrupt remapping: on" "${LOG}"; then
            echo "==> the IOMMU run (intremap=on) did not switch interrupt remapping on" >&2
            exit 1
        fi
        echo "==> host check: interrupts came through the IOMMU's remapping table"
    fi
    echo "==> host check: every driver worked behind the IOMMU; only the test device was stopped"
fi

# No interrupt line may have been masked for firing unclaimed (K66): that
# is a polled device with its legacy interrupt left on, and it silences
# every other device on the line.
if [ "${STATUS}" = 33 ] && grep -a "keeps firing but no driver claims it" "${LOG}"; then
    echo "==> AN INTERRUPT LINE WAS MASKED: some device raises interrupts nobody handles" >&2
    exit 1
fi

case "${STATUS}" in
    33)  echo "==> ALL KERNEL TESTS PASSED"; exit 0 ;;
    35)  echo "==> KERNEL TESTS FAILED" >&2; exit 1 ;;
    124) echo "==> TIMEOUT: the kernel did not finish within ${TIMEOUT_SECONDS}s (hang?)" >&2; exit 1 ;;
    *)   echo "==> KERNEL CRASHED OR RESET (QEMU exit status ${STATUS})" >&2; exit 1 ;;
esac
