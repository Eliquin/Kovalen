#!/usr/bin/env bash
# =============================================================================
# classic-shots.sh - the Classic layout's taskbar with its battery and its
# tray (PLAN.md K187, K190), checked and kept as pictures to look at.
#
#   tests/classic-shots.sh       (after `make build/kovalen-sim.iso`; under
#                                 the QEMU lock like every QEMU run)
#
# build/kovalen-sim.iso (the test kernel: `battery simulate ...` goes in
# on COM2, drivers/acpi/ec_sim_serial.c) boots in QEMU with the KTEST SSDT (a battery, a charger, a
# lid: `battery simulate`, see tests/battery-test.sh); keys and the PS/2
# pointer's moves and clicks go in through QEMU's monitor, the kernel log
# is read from the serial line (console-drive.py). It logs in as root,
# opens a Terminal, and there:
#   config set desktop layout.style classic     the taskbar at the bottom
#   battery simulate 60     on battery: the icon left of the clock -> taskbar-battery
#   (click the battery)     its flyout, above the taskbar          -> battery-flyout
#   battery simulate 60 ac  the charger in: the bolt               -> taskbar-charging
#   Ctrl+Space, Win+Down    Search minimized: into the tray        -> taskbar-tray
#   (click the chevron)     the tray's flyout, Search's icon in it -> tray-flyout
#   Ctrl+Space              Search back from the tray              -> summoned
# The battery and the flyouts are checked in the pictures
# (tests/host/classic_taskbar_check.py). The pictures land in
# build/classic-shots/*.png (not committed). Where the pointer goes is
# counted in pixels from the bottom-right corner: BATTERY_LEFT and
# TRAY_LEFT (the icons' middles) override the defaults for another screen
# size. Options: TIMEOUT=s (per step, default 180).
# =============================================================================
set -u
W=build/classic-shots
TIMEOUT="${TIMEOUT:-180}"
ISO="${ISO:-build/kovalen-sim.iso}"
SSDT=tests/acpi/ktest-ssdt.aml
[ -f "$ISO" ] || { echo "error: $ISO is missing (make build/kovalen-sim.iso)" >&2; exit 2; }
[ -f "$SSDT" ] || { echo "error: $SSDT is missing" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
python3 -c 'import PIL' 2>/dev/null || { echo "error: python3 with PIL is needed" >&2; exit 2; }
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
BATTERY_LEFT="${BATTERY_LEFT:-122}"
TRAY_LEFT="${TRAY_LEFT:-151}"

# The pointer (relative moves, small steps): into a corner, then there.
moves() {   # moves DX DY: in steps of at most 5 pixels
    local dx=$1 dy=$2 sx sy
    while [ "$dx" -ne 0 ] || [ "$dy" -ne 0 ]; do
        sx=$dx; sy=$dy
        [ "$sx" -gt 5 ] && sx=5; [ "$sx" -lt -5 ] && sx=-5
        [ "$sy" -gt 5 ] && sy=5; [ "$sy" -lt -5 ] && sy=-5
        echo "monitor mouse_move $sx $sy"
        dx=$((dx - sx)); dy=$((dy - sy))
    done
}
bottom_right() { local i; for i in $(seq 1 12); do echo "monitor mouse_move 300 300"; done; }
click_at() {    # click_at LEFT: the taskbar's middle, LEFT pixels from the right
    bottom_right
    moves "-$1" -20
    echo "sleep 1"
    echo "monitor mouse_button 1"
    echo "sleep 0.2"
    echo "monitor mouse_button 0"
}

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
type config set desktop layout.style classic
sleep 4
# On battery: the icon left of the clock, then its flyout.
serial battery simulate 60
expect Test serial input: battery simulate 60
sleep 4
screendump $W/taskbar-battery.ppm
$(click_at "$BATTERY_LEFT")
sleep 3
screendump $W/battery-flyout.ppm
key esc
sleep 1
# The charger in: the bolt.
serial battery simulate 60 ac
expect Test serial input: battery simulate 60 ac
expect ACPI power: the charger was plugged in
sleep 3
screendump $W/taskbar-charging.ppm
# Search, minimized: into the taskbar's tray.
key ctrl-spc
sleep 25
key meta_l-down
sleep 4
screendump $W/taskbar-tray.ppm
$(click_at "$TRAY_LEFT")
sleep 3
screendump $W/tray-flyout.ppm
key esc
sleep 2
key ctrl-spc
sleep 8
screendump $W/summoned.ppm
STEPS

echo "==> Taking the Classic taskbar's pictures"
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
if [ "$verdict" = PASS ]; then
    for check in "battery taskbar-battery" "flyout battery-flyout" "flyout tray-flyout"; do
        set -- $check
        if ! why=$(python3 tests/host/classic_taskbar_check.py "$1" "$W/$2.ppm" 2>&1); then
            verdict="FAIL: $why"
            break
        fi
    done
fi
for f in "$W"/*.ppm; do
    [ -f "$f" ] || continue
    python3 -c 'import sys; from PIL import Image; Image.open(sys.argv[1]).save(sys.argv[2])' \
        "$f" "${f%.ppm}.png" && rm -f "$f"
done
echo "$verdict"
ls "$W"/*.png 2>/dev/null
[ "$verdict" = PASS ]
