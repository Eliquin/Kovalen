#!/usr/bin/env bash
# =============================================================================
# battery-test.sh - K step B's end-to-end check: the battery runs down, the
# desktop warns, and at 2 % Kovalen shuts down cleanly by itself.
#
#   tests/battery-test.sh        (make test-battery; after `make
#                                 build/kovalen-sim.iso`; under the QEMU
#                                 lock like every QEMU run)
#
# build/kovalen-sim.iso (the development stick with the TEST kernel: it
# reads `battery simulate ...` from COM2, drivers/acpi/ec_sim_serial.c -
# Terminals run kosh, which has no way to the simulated EC, on purpose)
# boots in QEMU with the KTEST SSDT (tests/acpi/ktest-ssdt.aml:
# a battery, an AC adapter, a lid and the EC they sit behind). Keys and
# the PS/2 pointer's moves and clicks go in through QEMU's
# monitor, the kernel log is read from the serial line (console-drive.py).
# It logs in as root, opens a Terminal, and sends on COM2:
#   battery simulate 60 ac  the charger in: the tray icon with its bolt
#   (click the icon)        the battery's flyout                   -> PNG
#   battery simulate 9      on battery, 9 %: "Battery low"         -> PNG
#   sysmon, Devices         the battery's row and its details      -> PNG
#   settings power          Settings > Power                       -> PNG
#   battery simulate 4      "Battery very low" and its message box -> PNG
#   battery simulate 2      the kernel shuts down on its own, urgently:
#                           initk gets 5 s for the services, the kernel
#                           saves with the short budgets (both logged),
#                           and QEMU powers off.
# The pictures land in build/battery-test/*.png (not committed).
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
W=build/battery-test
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
# The pointer is a PS/2 mouse (relative moves): pushed into the top-right
# corner, then BATTERY_LEFT counts left and BATTERY_DOWN down in small
# steps to the battery icon (left of the bell and the power button).
LEFT="${BATTERY_LEFT:-65}"
DOWN="${BATTERY_DOWN:-12}"
to_battery() {
    local i
    for i in $(seq 1 12); do echo "monitor mouse_move 300 -300"; done
    for i in $(seq 1 $((LEFT / 5))); do echo "monitor mouse_move -5 0"; done
    for i in $(seq 1 $((DOWN / 3))); do echo "monitor mouse_move 0 3"; done
    echo "sleep 1"
    echo "monitor mouse_button 1"
    echo "sleep 0.2"
    echo "monitor mouse_button 0"
}
CLICK_BATTERY="$(to_battery)"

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
# Charging: the icon with its bolt, then its flyout.
serial battery simulate 60 ac
expect Test serial input: battery simulate 60 ac
expect ACPI power: the charger was plugged in
sleep 3
screendump $W/tray-charging.ppm
$CLICK_BATTERY
sleep 2
screendump $W/tray-popup-charging.ppm
key esc
sleep 1
# On battery, 9 %: the first warning.
serial battery simulate 9
expect Test serial input: battery simulate 9
expect ACPI power: battery low (9.0 %)
sleep 3
screendump $W/low-notification.ppm
$CLICK_BATTERY
sleep 2
screendump $W/tray-popup-low.ppm
key esc
sleep 1
# The System Monitor: Devices, the battery's row.
key meta_l-r
sleep 2
type sysmon
sleep 8
key ctrl-5
sleep 2
type battery
sleep 3
screendump $W/sysmon-devices.ppm
key ctrl-7
sleep 3
key end
sleep 2
screendump $W/sysmon-diagnostics.ppm
key ctrl-q
sleep 3
# Settings > Power.
key meta_l-r
sleep 2
type settings power
sleep 8
screendump $W/settings-power.ppm
key alt-f4
sleep 3
# 4 %: very low - a notification and a message box that stays.
serial battery simulate 4
expect Test serial input: battery simulate 4
expect ACPI power: battery very low (4.0 %)
sleep 3
screendump $W/very-low.ppm
# The message box has the keyboard now: OK closes it.
key ret
sleep 2
# 2 %: Kovalen shuts down by itself.
serial battery simulate 2
expect Test serial input: battery simulate 2
expect ACPI power: the battery is empty
expect initk: every service stopped
STEPS

echo "==> Running the battery down"
timeout $((TIMEOUT * 15)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
    -cdrom "$ISO" -boot d -vga std -display none -no-reboot -nic none \
    -machine vmport=off -acpitable "file=$SSDT" \
    -serial "file:$LOG" -serial "unix:$SERIAL_IN,server,nowait" -monitor "unix:$SOCK,server,nowait" >"$W/qemu.txt" 2>&1 &
qemu=$!
verdict=""
why=$(SERIAL_IN="$SERIAL_IN" python3 tests/console-drive.py "$SOCK" "$LOG" "$W/steps" "$TIMEOUT" 2>&1) || verdict="FAIL: $why"
# QEMU should power off by itself now; give it a moment.
for _ in $(seq 1 30); do
    kill -0 "$qemu" 2>/dev/null || break
    sleep 1
done
powered_off=yes
if kill -0 "$qemu" 2>/dev/null; then
    powered_off=no
    kill "$qemu" 2>/dev/null
fi
wait "$qemu" 2>/dev/null
t=$(sed 's/\x1b\[[0-9;=?]*[a-zA-Z]//g' "$LOG" | tr -s ' \r' ' ')
if [ -z "$verdict" ]; then
    if grep -q "PANIC" <<<"$t"; then
        verdict="FAIL: the kernel panicked"
    elif [ "$powered_off" != yes ]; then
        verdict="FAIL: QEMU was still running after the shutdown"
    elif [ "$(grep -c "ACPI power: battery low (" <<<"$t")" != 1 ]; then
        verdict="FAIL: 'battery low' was not logged exactly once"
    elif ! grep -q "initk: urgent shutdown asked for by the kernel" <<<"$t"; then
        verdict="FAIL: initk was not asked for an urgent shutdown"
    elif ! grep -q "Power: urgent shutdown asked for by the power policy: saving everything" <<<"$t"; then
        verdict="FAIL: the kernel's save was not the urgent one"
    elif ! grep -q "Power: writing and unmounting the volumes: [0-9]* ms" <<<"$t"; then
        verdict="FAIL: the save's phases were not logged"
    else
        verdict=PASS
    fi
fi
# The pictures, as PNG (a person looks at them; never committed).
for f in "$W"/*.ppm; do
    [ -f "$f" ] || continue
    if python3 -c 'import PIL' 2>/dev/null; then
        python3 -c 'import sys; from PIL import Image; Image.open(sys.argv[1]).save(sys.argv[2])' \
            "$f" "${f%.ppm}.png"
    elif command -v convert >/dev/null; then
        convert "$f" "${f%.ppm}.png"
    fi
done
echo "$verdict"
if [ "$verdict" = PASS ]; then
    echo "==> THE BATTERY RAN DOWN AND KOVALEN SHUT DOWN CLEANLY (log and pictures in $W/)"
    exit 0
fi
echo "==> THE BATTERY TEST FAILED (log and pictures in $W/)"
exit 1
