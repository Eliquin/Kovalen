#!/usr/bin/env bash
# =============================================================================
# power-shots.sh - pictures of the processor's power management (PLAN.md
# K step C) for a person to look at: Settings > Power's "Power mode", the
# shell's `power` and the System Monitor's "Processor power" sensors.
#
#   tests/power-shots.sh         (after `make kovalen.iso`; under the QEMU
#                                 lock like every QEMU run)
#
# kovalen.iso boots in QEMU (TEST_CPU, default max: MWAIT's C1) with the
# KTEST SSDT (a battery, a charger, a lid); keys go in through QEMU's
# monitor and the kernel log is read from the serial line
# (console-drive.py, as tests/sysmon-shots.sh does). It logs in as root:
#   terminal, power                 profile, idle states, clocks -> power-cmd
#   settings power, the wheel       Settings > Power             -> settings-power
#   sysmon, Ctrl+2, End             the idle states' shares      -> sysmon-cpu
# The pictures land in build/power-shots/*.png (not committed).
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
W=build/power-shots
TIMEOUT="${TIMEOUT:-120}"
ISO="${ISO:-kovalen.iso}"
SSDT=tests/acpi/ktest-ssdt.aml
[ -f "$ISO" ] || { echo "error: $ISO is missing (make kovalen.iso)" >&2; exit 2; }
[ -f "$SSDT" ] || { echo "error: $SSDT is missing" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
ACCEL=()
if [ -w /dev/kvm ]; then ACCEL=(-enable-kvm); else ACCEL=(-cpu "${TEST_CPU:-max}"); fi
mkdir -p "$W"
rm -f "$W"/*.ppm "$W"/*.png "$W/serial.log" "$W/monitor"
LOG="$W/serial.log"
SOCK="$W/monitor"
PASSWORD=secret12

cat > "$W/steps" <<STEPS
# Log in: root's built-in password, then a new one twice.
expect Session: login screen started
sleep 4
# The login screen's first stage: Enter opens the sign-in.
key ret
type root
type toor
sleep 2
type $PASSWORD
type $PASSWORD
expect Session: the desktop is ready
sleep 3
key meta_l-r
sleep 2
type terminal
sleep 6
key meta_l-up
sleep 2
type power
sleep 4
screendump $W/power-cmd.ppm
key meta_l-r
sleep 2
type settings power
sleep 8
key meta_l-up
sleep 2
# The pointer rests over the page: its wheel scrolls to "Power mode".
$(for i in $(seq 1 12); do echo "monitor mouse_move 0 0 3"; echo "sleep 0.3"; done)
sleep 2
screendump $W/settings-power.ppm
key ctrl-q
sleep 2
key meta_l-r
sleep 2
type sysmon
sleep 8
key meta_l-up
sleep 6
key ctrl-2
sleep 2
# End: the table's last rows, the "Processor power" group among them.
key end
sleep 3
screendump $W/sysmon-cpu.ppm
key ctrl-q
sleep 3
STEPS

echo "==> Taking the power pictures"
timeout $((TIMEOUT * 10)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
    -cdrom "$ISO" -boot d -vga std -display none -no-reboot -nic none \
    -machine vmport=off -acpitable "file=$SSDT" \
    -serial "file:$LOG" -monitor "unix:$SOCK,server,nowait" >"$W/qemu.txt" 2>&1 &
qemu=$!
verdict=PASS
why=$(python3 tests/console-drive.py "$SOCK" "$LOG" "$W/steps" "$TIMEOUT" 2>&1) || verdict="FAIL: $why"
kill "$qemu" 2>/dev/null
wait "$qemu" 2>/dev/null
if grep -aq "PANIC" "$LOG"; then
    verdict="FAIL: the kernel panicked"
fi
for f in "$W"/*.ppm; do
    [ -f "$f" ] || continue
    if python3 -c 'import PIL' 2>/dev/null; then
        python3 -c 'import sys; from PIL import Image; Image.open(sys.argv[1]).save(sys.argv[2])' \
            "$f" "${f%.ppm}.png" && rm -f "$f"
    elif command -v convert >/dev/null; then
        convert "$f" "${f%.ppm}.png" && rm -f "$f"
    fi
done
echo "$verdict"
ls "$W"/*.png 2>/dev/null
[ "$verdict" = PASS ]
