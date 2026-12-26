#!/usr/bin/env bash
# =============================================================================
# chooser-shots.sh - pictures of the system file chooser (TK5, portalk) as
# a real app shows it, for a person to look at: the system mark on its
# frame (docs/TOOLKIT.md section 9), Save as and Open from Notepad.
#
#   tests/chooser-shots.sh       (after `make kovalen.iso`; under the QEMU
#                                 lock like every QEMU run)
#
# kovalen.iso boots in QEMU; keys go in through QEMU's monitor, the kernel
# log is read from the serial line (console-drive.py). It logs in as root
# and then:
#   Win+R notepad, h i      Notepad with a line typed
#   Ctrl+Shift+S            the chooser asks where to save        -> save
#   Esc, Ctrl+O             the chooser asks what to open         -> open
#   Esc, then the light theme and Ctrl+Shift+S again             -> save-light
# The pictures land in build/chooser-shots/*.png (not committed).
# Options: TIMEOUT=s (per step).
# =============================================================================
set -u
W=build/chooser-shots
TIMEOUT="${TIMEOUT:-180}"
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
sleep 4
key meta_l-r
sleep 3
type notepad
sleep 10
key h
key i
sleep 1
key ctrl-shift-s
sleep 10
screendump $W/save.ppm
key esc
sleep 3
key ctrl-o
sleep 10
screendump $W/open.ppm
key esc
sleep 3
# The light theme (the terminal: Win+R terminal), then Save as again.
key meta_l-r
sleep 3
type terminal
sleep 8
type config set system appearance.theme light
sleep 3
type exit
sleep 4
key ctrl-shift-s
sleep 10
screendump $W/save-light.ppm
STEPS

echo "==> Taking the chooser's pictures"
timeout $((TIMEOUT * 12)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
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
