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
# Usage: tests/run-tests.sh path/to/learnos-test.iso
# =============================================================================
set -u

ISO="${1:?usage: run-tests.sh ISO}"
LOG="build/test-serial.log"
TIMEOUT_SECONDS=120

if ! command -v qemu-system-x86_64 >/dev/null 2>&1; then
    echo "error: qemu-system-x86_64 is not installed (try: sudo apt install qemu-system-x86)" >&2
    exit 2
fi

# Use hardware acceleration if this machine supports it; it is much faster.
ACCEL=()
EXTRA_QEMU_ARGS=()
# Set TEST_UEFI=1 to boot with UEFI firmware instead of BIOS.
# Set TEST_CPU=max to test with a CPU model that has SMEP/SMAP (no KVM).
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

timeout "${TIMEOUT_SECONDS}" qemu-system-x86_64 \
    -M pc -m 256M "${ACCEL[@]}" "${EXTRA_QEMU_ARGS[@]}" \
    -cdrom "${ISO}" \
    -display none \
    -serial "file:${LOG}" \
    -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
    -no-reboot
STATUS=$?

# Show the kernel's test output.
cat "${LOG}"
echo

case "${STATUS}" in
    33)  echo "==> ALL KERNEL TESTS PASSED"; exit 0 ;;
    35)  echo "==> KERNEL TESTS FAILED" >&2; exit 1 ;;
    124) echo "==> TIMEOUT: the kernel did not finish within ${TIMEOUT_SECONDS}s (hang?)" >&2; exit 1 ;;
    *)   echo "==> KERNEL CRASHED OR RESET (QEMU exit status ${STATUS})" >&2; exit 1 ;;
esac
