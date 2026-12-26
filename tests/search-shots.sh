#!/usr/bin/env bash
# =============================================================================
# search-shots.sh - pictures of the Search app for a person to look at:
# its window, the columns being resized, its Settings window, its tray
# icon's menu, and Ctrl+Space bringing it back from the tray.
#
#   tests/search-shots.sh        (after `make kovalen.iso`; under the QEMU
#                                 lock like every QEMU run)
#
# kovalen.iso boots in QEMU; keys and the PS/2 pointer's moves and clicks
# go in through QEMU's monitor, the kernel log is read from the serial
# line (console-drive.py, as tests/battery-test.sh does). It logs in as
# root and then:
#   Ctrl+Space              the desktop starts Search (nothing runs yet)
#   b m p                   a search, the window maximized       -> main
#   (drag Name's edge)      the columns resized, the pointer a <-> -> columns
#   Ctrl+,                  the Settings window                  -> settings
#   Win+Down, Win+Down      minimized: into the tray             -> tray
#   (the tray's chevron, then a right click on Search's icon)
#                           the icon's menu                      -> tray-menu
#   Ctrl+Space              Search is back, its search selected  -> summoned
# The pictures land in build/search-shots/*.png (not committed).
# Where the pointer goes is counted in pixels from the screen's corners;
# EDGE_X/EDGE_Y (Name's right edge in the header, the window maximized)
# and TRAY_LEFT (the tray's chevron, from the top-right corner) override
# the defaults for another screen size. Options: TIMEOUT=s (per step).
# =============================================================================
set -u
W=build/search-shots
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
EDGE_X="${EDGE_X:-378}"
EDGE_Y="${EDGE_Y:-117}"
TRAY_LEFT="${TRAY_LEFT:-137}"
DRAG="${DRAG:-150}"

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
top_left() { local i; for i in $(seq 1 12); do echo "monitor mouse_move -300 -300"; done; }
top_right() { local i; for i in $(seq 1 12); do echo "monitor mouse_move 300 -300"; done; }
click() {   # click BUTTON (1 left, 2 right)
    echo "monitor mouse_button $1"
    echo "sleep 0.2"
    echo "monitor mouse_button 0"
}
keys() {    # one key per letter: `type` would press Enter too
    local word=$1 i
    for ((i = 0; i < ${#word}; i++)); do echo "key ${word:i:1}"; echo "sleep 0.3"; done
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
sleep 4
# Ctrl+Space: Search is not running, so the desktop starts it.
key ctrl-spc
sleep 25
$(keys bmp)
sleep 3
key meta_l-up
sleep 6
screendump $W/main.ppm
# Name's right edge in the header: the pointer turns into <->, then a drag.
$(top_left)
$(moves "$EDGE_X" "$EDGE_Y")
sleep 2
screendump $W/columns-hover.ppm
monitor mouse_button 1
sleep 0.3
$(moves "$DRAG" 0)
sleep 0.3
monitor mouse_button 0
sleep 3
screendump $W/columns.ppm
# The Settings window (Ctrl+, - the gear in the status bar does the same).
key ctrl-comma
sleep 6
screendump $W/settings.ppm
key esc
sleep 2
# Minimized (restore from maximized, then minimize): into the tray.
key meta_l-down
sleep 2
key meta_l-down
sleep 4
screendump $W/tray.ppm
# The tray's chevron, then a right click on Search's icon in the flyout.
$(top_right)
$(moves "-$TRAY_LEFT" 14)
sleep 1
$(click 1)
sleep 3
screendump $W/tray-flyout.ppm
$(top_right)
$(moves -237 62)
sleep 1
$(click 2)
sleep 3
screendump $W/tray-menu.ppm
key esc
sleep 2
key esc
sleep 2
# Ctrl+Space again: out of the tray, the search selected for typing.
key ctrl-spc
sleep 8
screendump $W/summoned.ppm
STEPS

echo "==> Taking Search's pictures"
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
