#!/usr/bin/env bash
# =============================================================================
# early-fault-test.sh - a fault before the kernel's interrupt table must be
# reported, not a silent restart or black screen (K139).
#
# The ISO's only entry boots with "selftest early_fault_test": kmain then
# reads a non-canonical address right after reading the boot loader's
# answers - before the screen and the interrupt table, where the Lenovo
# Legion's black screen came from. The early interrupt table
# (idt_init_early) must catch it and say what and where on the serial
# port. Checked under BIOS and, when OVMF is installed, UEFI.
# =============================================================================
set -u
ISO="$1"
OVMF="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OUT=build/early-fault
mkdir -p "$OUT"
status=0

# The machine halts after the report and never exits, so QEMU is stopped
# once the whole report is in the log, or after LIMIT seconds. A fixed
# 12 s run was too short once the test image grew (TK10's C# programs):
# OVMF reads every boot file first, and the report came after 10.9 s
# without KVM. timeout -k: a QEMU that ignores SIGTERM (seen once) is
# killed, never left holding up the test run.
LIMIT=90
reported() {   # reported LOG
    grep -aq "\[early boot\] FATAL: General protection fault" "$1" &&
    grep -aq "before the kernel's own interrupt table was ready" "$1" &&
    grep -aq "at rip " "$1"
}

check() {   # check NAME QEMU-ARGS...
    local name="$1"; shift
    local log="$OUT/$name.log"
    : > "$log"
    timeout -k 5 "$LIMIT" qemu-system-x86_64 -M q35 -m 256M -cdrom "$ISO" -display none \
        -serial "file:$log" -no-reboot "$@" >/dev/null 2>&1 &
    local qemu=$! start=$SECONDS
    while kill -0 "$qemu" 2>/dev/null && ! reported "$log"; do
        sleep 0.2
    done
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    if reported "$log"; then
        echo "  PASS early fault reported ($name, $((SECONDS - start)) s)"
    else
        echo "  FAIL early fault ($name): no report in $log within $LIMIT s"
        status=1
    fi
}

check bios
if [ -r "$OVMF" ]; then
    check uefi -drive "if=pflash,format=raw,readonly=on,file=$OVMF"
else
    echo "  (UEFI case skipped: no $OVMF)"
fi
[ $status = 0 ] && echo "EARLY FAULT TEST PASSED" || echo "EARLY FAULT TEST FAILED"
exit $status
