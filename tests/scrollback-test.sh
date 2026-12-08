#!/usr/bin/env bash
# =============================================================================
# scrollback-test.sh - the console's scrollback at the keyboard, end to end.
#
#   tests/scrollback-test.sh [ISO]   (make test-scrollback; the ISO is
#                                     build/kovalen-console.iso: the boot
#                                     menu's "console only" entry, at once)
#
# The console only entry boots in QEMU; keys go in through QEMU's monitor
# (tests/console-drive.py). Root logs in (choosing a password, as on a
# first boot) and types `help`, which is longer than the screen. Then
# Shift+Page Up a few times, Shift+End, Shift+Page Up + Shift+Page Down,
# and Shift+Page Up + a letter, with a screendump after each; then `log`
# (the boot messages, also longer than the screen) and Shift+Page Up.
#
# The screendumps are READ: each character box is matched against the
# console's own font (src/lib/font.c), which gives the text on the screen.
# The checks:
#   - after `help` the screen ends with help's last line and no bar;
#   - each Shift+Page Up moves the text down by half the screen's lines,
#     with the bar "-- scrolled back N lines ..." on the last line, and
#     the lines above stay the same text (the history is in order);
#   - one of them shows help's FIRST line, which went off the screen;
#   - Shift+End, and Shift+Page Up then Shift+Page Down, give back the
#     screen exactly as it was, pixel for pixel;
#   - a letter typed while scrolled back brings the bottom back AND is
#     typed at the prompt;
#   - `log` scrolls back the same way.
# Screens and the log are kept in build/scrollback-test/.
# Options: TIMEOUT=s (seconds per step, default 120).
# =============================================================================
set -u
W=build/scrollback-test
ISO="${1:-build/kovalen-console.iso}"
TIMEOUT="${TIMEOUT:-120}"
PAGES=8                                 # Shift+Page Up presses, at most
[ -f "$ISO" ] || { echo "error: $ISO is missing (make build/kovalen-console.iso)" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
mkdir -p "$W"
rm -f "$W"/*.ppm "$W/serial.log" "$W/monitor"
LOG="$W/serial.log"
SOCK="$W/monitor"
PASSWORD=secret12

{
    cat <<STEPS
expect Session: console, because
expect Kovalen login:
sleep 2
type root
expect Password:
type toor
expect New password:
type $PASSWORD
expect The same again:
type $PASSWORD
expect @kovalen:
sleep 3
type help
expect Longer than the screen?
expect @kovalen:
sleep 2
screendump $W/help.ppm
STEPS
    for i in $(seq 1 $PAGES); do
        printf 'key shift-pgup\nsleep 1\nscreendump %s/back-%d.ppm\n' "$W" "$i"
    done
    cat <<STEPS
key shift-end
sleep 1
screendump $W/end.ppm
key shift-pgup
sleep 1
key shift-pgdn
sleep 1
screendump $W/down.ppm
key shift-pgup
sleep 1
key x
sleep 1
screendump $W/typed.ppm
key backspace
type log
expect Session: 'root' logged in
expect @kovalen:
sleep 2
screendump $W/log.ppm
key shift-pgup
sleep 1
screendump $W/log-back.ppm
STEPS
} > "$W/steps"

echo "==> The console's scrollback: help, then Shift+Page Up"
timeout $((TIMEOUT * 6)) qemu-system-x86_64 "${ACCEL[@]}" -m 1G -smp 2 \
    -cdrom "$ISO" -boot d -vga std -display none -no-reboot -nic none \
    -serial "file:$LOG" -monitor "unix:$SOCK,server,nowait" >"$W/qemu.txt" 2>&1 &
qemu=$!
verdict=""
why=$(python3 tests/console-drive.py "$SOCK" "$LOG" "$W/steps" "$TIMEOUT" 2>&1) || verdict="FAIL: $why"
sleep 1
kill "$qemu" 2>/dev/null
wait "$qemu" 2>/dev/null

if [ -z "$verdict" ] && grep -aq "KERNEL PANIC\|KERNEL CRASH" "$LOG"; then
    verdict="FAIL: the kernel crashed"
fi
if [ -z "$verdict" ]; then
    verdict=$(python3 - "$W" "$PAGES" src/lib/font.c <<'PY'
import re, sys

folder, pages, font_file = sys.argv[1], int(sys.argv[2]), sys.argv[3]
CELL_W, CELL_H, SCALE = 16, 18, 2       # drivers/screen.c

# The console's font: 8 bytes a character, bit 0 = the leftmost pixel.
glyphs = {}
for m in re.finditer(r'\{\s*((?:0x[0-9A-Fa-f]{2}\s*,?\s*){8})\}\s*,?\s*//\s*U\+([0-9A-Fa-f]{4})',
                     open(font_file).read()):
    rows = tuple(int(b, 16) for b in re.findall(r'0x[0-9A-Fa-f]{2}', m.group(1)))
    c = int(m.group(2), 16)
    if 0x20 <= c < 0x7F and rows not in glyphs:
        glyphs[rows] = chr(c)

def read_ppm(path):
    data = open(path, 'rb').read()
    fields, pos = [], 0
    while len(fields) < 4:                  # P6 width height maxval
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b'#':
            pos = data.index(b'\n', pos) + 1
            continue
        end = pos
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[pos:end])
        pos = end
    if fields[0] != b'P6':
        raise SystemExit('FAIL: %s is not a P6 picture' % path)
    return int(fields[1]), int(fields[2]), data[pos + 1:]

def screen_text(path):
    """The text on the screen, a string per text row ('?' = unknown)."""
    w, h, px = read_ppm(path)
    def pixel(x, y):
        i = (y * w + x) * 3
        return px[i:i + 3]
    lines = []
    for row in range(h // CELL_H):
        line = []
        for col in range(w // CELL_W):
            x0, y0 = col * CELL_W, row * CELL_H
            samples = [[pixel(x0 + SCALE * gx, y0 + SCALE * gy) for gx in range(8)]
                       for gy in range(8)]
            flat = [p for r in samples for p in r]
            # The background is one of the two most common colours (a
            # glyph such as '0' has more ink than background).
            colours = sorted(set(flat), key=flat.count, reverse=True)[:2]
            found = '?'
            for bg in colours:
                rows = tuple(sum(1 << gx for gx in range(8) if r[gx] != bg) for r in samples)
                if rows in glyphs:
                    found = glyphs[rows]
                    break
            line.append(found)
        lines.append(''.join(line).rstrip())
    return lines

def fail(message):
    print('FAIL: ' + message)
    sys.exit(0)

help_shot = folder + '/help.ppm'
live = screen_text(help_shot)
rows = len(live)
half = max(rows // 2, 1)
BAR = '-- scrolled back '
if any(l.startswith(BAR) for l in live):
    fail('a scroll bar on the screen before any Shift+Page Up')
if not any('Longer than the screen?' in l for l in live[-4:]):
    fail("help's last line is not at the bottom: %r" % live[-4:])
if any('Commands by category' in l for l in live):
    fail("help's first line is still on the screen: the test needs a longer list")

def scrolled(name, shot, previous, offset):
    """How far `shot` moved from `previous` (which was `offset` back)."""
    bar = shot[-1]
    m = re.match(r'-- scrolled back (\d+) lines: Shift\+Page Down, or type to return --', bar)
    if not m:
        fail('%s: no bar on the last line: %r' % (name, bar))
    moved = int(m.group(1)) - offset
    if moved <= 0 or moved > half:
        fail('%s: moved %d lines (half a screen is %d)' % (name, moved, half))
    # The text moved down by `moved` lines; the bar covers the last line.
    for r in range(moved, rows - 1):
        if shot[r] != previous[r - moved]:
            fail('%s: line %d is %r, expected %r (from the screen before)'
                 % (name, r, shot[r], previous[r - moved]))
    return moved

previous, offset, seen_top = live, 0, None
for i in range(1, pages + 1):
    shot = screen_text('%s/back-%d.ppm' % (folder, i))
    moved = scrolled('back-%d' % i, shot, previous, offset)
    if seen_top is None and any('Commands by category' in l for l in shot[:-1]):
        seen_top = i
    offset += moved
    previous = shot
    if moved < half:
        break                           # the oldest line is at the top
if seen_top is None:
    fail("help's first line never came back after %d x Shift+Page Up" % pages)

whole = read_ppm(help_shot)[2]
for name in ('end', 'down'):
    if read_ppm('%s/%s.ppm' % (folder, name))[2] != whole:
        fail('%s.ppm is not the screen as it was before scrolling' % name)

typed = screen_text(folder + '/typed.ppm')
if any(l.startswith(BAR) for l in typed):
    fail('typing while scrolled back left the bar on the screen')
prompt = [l for l in typed if '@kovalen:' in l]
if not prompt or not prompt[-1].endswith('x'):
    fail('the letter typed while scrolled back did not reach the prompt: %r' % typed[-2:])
log = screen_text(folder + '/log.ppm')
if any(l.startswith(BAR) for l in log):
    fail('a scroll bar on the screen after log: %r' % log[-2:])
scrolled('log-back', screen_text(folder + '/log-back.ppm'), log, 0)
print('PASS (%d lines a page; help\'s first line back after %d x Shift+Page Up)' % (half, seen_top))
PY
)
fi
echo "$verdict"
if [[ "$verdict" == PASS* ]]; then
    echo "==> THE CONSOLE SCROLLS BACK (log and screens in $W/)"
    exit 0
fi
echo "==> THE SCROLLBACK TEST FAILED (log and screens in $W/)"
exit 1
