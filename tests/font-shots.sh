#!/usr/bin/env bash
# =============================================================================
# font-shots.sh - pictures of the screens that draw the most text, to show
# that a change to the fonts or to how they are loaded changed nothing.
#
#   tests/font-shots.sh LABEL        (after `make kovalen.iso`; under the
#                                     QEMU lock like every QEMU run)
#   tests/font-shots.sh compare A B  count the pixels that differ between
#                                     build/fonts-shots/A and .../B
#
# kovalen.iso boots in QEMU with the clock fixed (-rtc base=...,clock=vm),
# keys go in through QEMU's monitor (tests/console-drive.py). It saves:
#   login       the login screen (Sans 13/16/20/28, Sans Bold)
#   desktop     the desktop after logging in as root
#   secure      the secure screen (Ctrl+Alt+Del)
#   notepad-NN  Notepad with typed text at every zoom step (Mono 12, 14,
#               16, 20 and 24: two of them were Notepad's own fonts)
#   terminal    a terminal after `ls /res/defaults` (Mono 14)
#   settings    the Settings app
# into build/fonts-shots/LABEL/*.png (not committed). Run it before and
# after a change, then `compare`: the clock, a blinking caret and the
# moment a picture is taken can differ, so look at what differs, not only
# at how much.
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
if [ "${1:-}" = compare ]; then
    [ $# -eq 3 ] || { echo "usage: $0 compare A B" >&2; exit 2; }
    exec python3 - "build/fonts-shots/$2" "build/fonts-shots/$3" <<'PY'
import os, sys
from PIL import Image, ImageChops
a, b = sys.argv[1], sys.argv[2]
worst = 0
for name in sorted(os.listdir(a)):
    if not name.endswith(".png") or not os.path.exists(os.path.join(b, name)):
        continue
    x = Image.open(os.path.join(a, name)).convert("RGB")
    y = Image.open(os.path.join(b, name)).convert("RGB")
    if x.size != y.size:
        print(f"{name}: sizes differ {x.size} {y.size}")
        worst = max(worst, 1)
        continue
    diff = ImageChops.difference(x, y)
    box = diff.getbbox()
    mask = diff.convert("L").point(lambda v: 255 if v else 0)
    count = mask.histogram()[255]
    print(f"{name}: {count} pixels differ" + (f" within {box}" if box else ""))
    if box:
        mask.save(os.path.join(b, name[:-4] + ".diff.png"))
PY
fi
LABEL="${1:-}"
[ -n "$LABEL" ] || { echo "usage: $0 LABEL | compare A B" >&2; exit 2; }
W=build/fonts-shots/$LABEL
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
expect Session: login screen started
sleep 5
screendump $W/login.ppm
# The login screen's first stage: Enter opens the sign-in.
key ret
type root
type toor
sleep 2
type $PASSWORD
type $PASSWORD
expect Session: the desktop is ready
sleep 6
screendump $W/desktop.ppm
key ctrl-alt-delete
expect Session: the secure screen started
expect is on top
sleep 2
screendump $W/secure.ppm
key esc
expect Session: the secure screen ended
sleep 2
key meta_l-r
sleep 2
type notepad
sleep 5
type The quick brown fox jumps over the lazy dog: 0123456789
type Sphinx of black quartz, judge my vow! (a+b)*c = <z> ~ | @ # \$ % &
type     indented;  'quotes' "double" _under_ /slash/ -minus- =equal=
sleep 2
key ctrl-minus
sleep 2
screendump $W/notepad-12.ppm
key ctrl-0
sleep 2
screendump $W/notepad-14.ppm
key ctrl-equal
sleep 2
screendump $W/notepad-16.ppm
key ctrl-equal
sleep 2
screendump $W/notepad-20.ppm
key ctrl-equal
sleep 2
screendump $W/notepad-24.ppm
key meta_l-r
sleep 2
type terminal
sleep 6
type ls /res/defaults
sleep 3
screendump $W/terminal.ppm
key meta_l-r
sleep 2
type settings
sleep 6
screendump $W/settings.ppm
STEPS

echo "==> Taking the font pictures ($LABEL)"
timeout $((TIMEOUT * 10)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
    -cdrom "$ISO" -boot d -vga std -display none -no-reboot -nic none \
    -machine vmport=off -rtc base=2026-06-01T10:00:00,clock=vm \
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
    python3 -c 'import sys; from PIL import Image; Image.open(sys.argv[1]).save(sys.argv[2])' \
        "$f" "${f%.ppm}.png" && rm -f "$f"
done
echo "$verdict"
ls "$W"/*.png 2>/dev/null
[ "$verdict" = PASS ]
