#!/usr/bin/env bash
# =============================================================================
# readme-shots.sh - the README's pictures, taken from the current build.
#
#   tests/readme-shots.sh        (after `make kovalen.iso`; under the QEMU
#                                 lock like every QEMU run)
#
# kovalen.iso boots in QEMU (1280x800); keys go in through QEMU's monitor
# and the kernel log is read from the serial line (console-drive.py):
#   the console once the kernel has started        -> boot-screen
#   the login screen                               -> login
#   log in as root; Files, Notepad with a few lines -> desktop
#   a terminal running `hw` and `uptime`           -> terminal
#   the Task Manager over them                     -> taskmgr
# The pictures land in build/readme-shots/*.png (not committed); copy the
# ones wanted to the top folder, where README.md shows them.
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
W=build/readme-shots
TIMEOUT="${TIMEOUT:-120}"
ISO="${ISO:-kovalen.iso}"
[ -f "$ISO" ] || { echo "error: $ISO is missing (make kovalen.iso)" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
mkdir -p "$W"
rm -f "$W"/*.ppm "$W"/*.png "$W/serial.log" "$W/monitor"
LOG="$W/serial.log"
SOCK="$W/monitor"
PASSWORD=secret12

cat > "$W/steps" <<STEPS
# The console once the kernel has started: its report and the services.
expect Session: login screen started
screendump $W/boot-screen.ppm
# The login screen: its first stage (the picture, Log in and the corner
# row), then Enter opens the sign-in (the blurred picture, the field and
# the build stamp) - README's picture is the sign-in.
sleep 6
screendump $W/login-first.ppm
key ret
sleep 2
screendump $W/login.ppm
# Log in: root's built-in password, then a new one twice.
type root
type toor
sleep 2
type $PASSWORD
type $PASSWORD
expect Session: the desktop is ready
sleep 5
# Files.
key meta_l-r
sleep 2
type files
sleep 8
# Notepad, with a few lines.
key meta_l-r
sleep 2
type notepad
sleep 6
type Kovalen - an operating system written to learn how one works.
type Every file explains why, not just what.
sleep 2
screendump $W/desktop.ppm
# A terminal: the hardware and the uptime.
key meta_l-r
sleep 2
type terminal
sleep 6
type hw
sleep 4
type uptime
sleep 3
screendump $W/terminal.ppm
# The Task Manager over them, after a few samples.
key meta_l-r
sleep 2
type taskmgr
sleep 15
screendump $W/taskmgr.ppm
STEPS

echo "==> Taking the README's pictures"
timeout $((TIMEOUT * 10)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
    -cdrom "$ISO" -boot d -vga std -display none -no-reboot -nic none \
    -machine vmport=off \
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
