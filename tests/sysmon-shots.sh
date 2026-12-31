#!/usr/bin/env bash
# =============================================================================
# sysmon-shots.sh - pictures of the System Monitor's Thermal, Power and
# Firmware pages, and of the shell's `sensors`, for a person to look at.
#
#   tests/sysmon-shots.sh        (after `make build/kovalen-sim.iso`; under
#                                 the QEMU lock like every QEMU run)
#
# build/kovalen-sim.iso (the test kernel: `battery simulate ...` goes in
# on COM2, drivers/acpi/ec_sim_serial.c) boots in QEMU with the KTEST SSDT (tests/acpi/ktest-ssdt.aml:
# a battery, a charger, a lid, two INT3403 sensors, a thermal zone and a
# display with _BCL/_BQC); keys go in through QEMU's monitor and the
# kernel log is read from the serial line (console-drive.py, as
# tests/battery-test.sh does). It logs in as root and then:
#   terminal, battery simulate 35   on battery (the simulated EC)
#   sensors                         every temperature            -> sensors
#   sysmon, maximized, 20 s         the power graph fills a little
#   Ctrl+3                          Thermal                      -> thermal
#   Ctrl+4                          Power                        -> power
#   Ctrl+6                          Firmware                     -> firmware
#   Ctrl+5, "fan"                   Devices: the fans' row       -> devices-fans
# The pictures land in build/sysmon-shots/*.png (not committed).
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
W=build/sysmon-shots
TIMEOUT="${TIMEOUT:-120}"
ISO="${ISO:-build/kovalen-sim.iso}"
SSDT=tests/acpi/ktest-ssdt.aml
[ -f "$ISO" ] || { echo "error: $ISO is missing (make build/kovalen-sim.iso)" >&2; exit 2; }
[ -f "$SSDT" ] || { echo "error: $SSDT is missing" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
mkdir -p "$W"
rm -f "$W"/*.ppm "$W"/*.png "$W/serial.log" "$W/monitor" "$W/serial-in"
LOG="$W/serial.log"
SOCK="$W/monitor"
# COM2: the test kernel reads `battery simulate ...` there
# (drivers/acpi/ec_sim_serial.c; console-drive.py's `serial` step).
SERIAL_IN="$W/serial-in"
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
serial battery simulate 35
expect Test serial input: battery simulate 35
sleep 3
sleep 2
type sensors
sleep 4
screendump $W/sensors.ppm
# The System Monitor, maximized; a few samples for the power graph.
key meta_l-r
sleep 2
type sysmon
sleep 8
key meta_l-up
sleep 20
key ctrl-3
sleep 3
screendump $W/thermal.ppm
key ctrl-4
sleep 3
screendump $W/power.ppm
key ctrl-6
sleep 3
screendump $W/firmware.ppm
key ctrl-5
sleep 2
type fan
sleep 3
screendump $W/devices-fans.ppm
key ctrl-q
sleep 3
STEPS

echo "==> Taking the System Monitor's pictures"
timeout $((TIMEOUT * 10)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
    -cdrom "$ISO" -boot d -vga std -display none -no-reboot -nic none \
    -machine vmport=off -acpitable "file=$SSDT" \
    -serial "file:$LOG" -serial "unix:$SERIAL_IN,server,nowait" -monitor "unix:$SOCK,server,nowait" >"$W/qemu.txt" 2>&1 &
qemu=$!
verdict=PASS
why=$(SERIAL_IN="$SERIAL_IN" python3 tests/console-drive.py "$SOCK" "$LOG" "$W/steps" "$TIMEOUT" 2>&1) || verdict="FAIL: $why"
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
