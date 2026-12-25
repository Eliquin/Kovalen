#!/usr/bin/env bash
# =============================================================================
# secure-screen-test.sh - the secure screen and the lock, end to end
# (boot hardening item 9, docs/SERVICES.md section 14).
#
#   tests/secure-screen-test.sh       (make test-secure-screen; after
#                                      `make kovalen.iso`)
#
# kovalen.iso boots in QEMU; keys go in through QEMU's monitor, the kernel
# log is read from the serial line (tests/console-drive.py). It logs in as
# root (choosing a password, as on a first boot), then:
#   1. Ctrl+Alt+Del: the kernel starts the secure screen over the desktop;
#      Esc (Cancel) ends it.
#   2. Ctrl+Alt+Del, Enter (Lock): the session is locked.
#   3. Ctrl+Alt+Backspace while locked: takes nothing.
#   4. Typing on the curtain does nothing; Ctrl+Alt+Del lifts it; a wrong
#      password is refused; the right one unlocks.
#   5. Ctrl+Alt+Del, Down, Enter (Sign out): the session ends and the
#      login screen comes back.
# Screens are saved in build/secure-screen-test/ for a person to look at.
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
W=build/secure-screen-test
TIMEOUT="${TIMEOUT:-120}"
ISO="${ISO:-kovalen.iso}"
[ -f "$ISO" ] || { echo "error: $ISO is missing (make kovalen.iso)" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
mkdir -p "$W"
rm -f "$W"/*.ppm "$W/serial.log" "$W/monitor"
LOG="$W/serial.log"
SOCK="$W/monitor"
PASSWORD=secret12

cat > "$W/steps" <<STEPS
# Log in: root's built-in password, then a new one twice.
expect Session: login screen started
sleep 4
screendump $W/0-first.ppm
# The corner's Keyboard layout (K770): Tab to it, open it, choose the
# next layout (UK: the same letters and digits as US, so the name and
# passwords below type the same), and Shift+Tab back to Log in. The
# kernel lets the session's login screen switch it while nobody is
# logged in; once root logs in, it puts US back (expected below).
key tab
key ret
sleep 1
key down
key ret
sleep 1
screendump $W/0-layout.ppm
key shift-tab
# The first stage (owner, 25 December 2026): "root" typed here must go
# nowhere; its Enter opens the sign-in. Had a hidden field kept the
# letters, the name below would be "rootroot" and the login fail.
type root
sleep 1
screendump $W/0-login.ppm
type root
type toor
sleep 2
type $PASSWORD
type $PASSWORD
expect Session: the keyboard layout is 'us' again, as before the login screen
expect Session: the desktop is ready
sleep 3
screendump $W/1-desktop.ppm

# 1. Ctrl+Alt+Del, then Cancel.
key ctrl-alt-delete
expect Session: the secure screen started
expect is on top
sleep 2
screendump $W/2-menu.ppm
key esc
expect Session: the secure screen ended
sleep 2
screendump $W/3-desktop-again.ppm

# 2. Lock from the menu.
key ctrl-alt-delete
expect Session: the secure screen started
expect is on top
sleep 2
key ret
expect Session: 'root' locked the screen
sleep 2
screendump $W/4-curtain.ppm

# 3. The emergency exit takes nothing now.
key ctrl-alt-backspace
sleep 2

# 4. Typing on the curtain does nothing; Ctrl+Alt+Del lifts it.
type nothing
key ctrl-alt-delete
sleep 2
screendump $W/5-sign-in.ppm
type wrongpass
sleep 4
type $PASSWORD
expect Session: 'root' unlocked the screen
expect Session: the secure screen ended - unlocked
sleep 3
screendump $W/6-unlocked.ppm

# 5. Sign out from the menu.
key ctrl-alt-delete
expect Session: the secure screen started
expect is on top
sleep 2
key down
key ret
expect Session: 'root' logged out
expect Session: login screen started
STEPS

echo "==> The secure screen and the lock, end to end"
timeout $((TIMEOUT * 12)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
    -cdrom "$ISO" -boot d -vga std -display none -no-reboot -nic none \
    -serial "file:$LOG" -monitor "unix:$SOCK,server,nowait" >"$W/qemu.txt" 2>&1 &
qemu=$!
verdict=""
why=$(python3 tests/console-drive.py "$SOCK" "$LOG" "$W/steps" "$TIMEOUT" 2>&1) || verdict="FAIL: $why"
sleep 1
kill "$qemu" 2>/dev/null
wait "$qemu" 2>/dev/null
t=$(sed 's/\x1b\[[0-9;=?]*[a-zA-Z]//g' "$LOG" | tr -s ' \r' ' ')
if [ -z "$verdict" ]; then
    if grep -q "Ctrl+Alt+Backspace took\|taken back from" <<<"$t"; then
        verdict="FAIL: Ctrl+Alt+Backspace took something while locked"
    elif grep -q "PANIC" <<<"$t"; then
        verdict="FAIL: the kernel panicked"
    elif grep -q "secure screen crashed\|can't start the secure screen" <<<"$t"; then
        verdict="FAIL: the secure screen crashed or didn't start"
    elif [ "$(grep -o "'root' unlocked the screen" <<<"$t" | wc -l)" != 1 ]; then
        verdict="FAIL: the wrong password unlocked, or the right one didn't"
    elif ! grep -q "Kovalen development, kernel [A-Z][a-z]*-[0-9][0-9]*, commit [0-9a-f]\{7\}" <<<"$t"; then
        verdict="FAIL: the boot log does not start by saying which build this is"
    elif ! why=$(python3 tests/host/version_corner_check.py "$W/0-login.ppm" login \
                 "$W/5-sign-in.ppm" lock "$W/0-first.ppm" first 2>&1); then
        verdict="FAIL: $why"
    else
        verdict=PASS
    fi
fi
echo "$verdict"
if [ "$verdict" = PASS ]; then
    echo "==> THE SECURE SCREEN COVERS, LOCKS AND UNLOCKS (log and screens in $W/)"
    exit 0
fi
echo "==> THE SECURE SCREEN TEST FAILED (log and screens in $W/)"
exit 1
