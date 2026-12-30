#!/usr/bin/env bash
# =============================================================================
# service-kill-test.sh - Foundation 2's exit check (PLAN.md, item 7):
# killing a service makes initk start it again, and the desktop keeps
# working meanwhile.
#
#   tests/service-kill-test.sh        (make test-service-kill; after
#                                      `make build/kovalen-satarw.iso`)
#
# The development stick with "sata=rw" (build/kovalen-satarw.iso: the
# FAT32 disk below is SATA, read-only without it, and root's new password
# is saved there) boots in QEMU with a network card and that disk; keys go
# in through QEMU's monitor, the kernel log is read from the serial line
# (tests/console-drive.py). It logs in as root, opens a Terminal with
# Win+R, and there (kosh, with /bin/kill: the kernel decides, audit 13)
# kills each service by name, one after another:
#   netk, diskk, sessionk   each must be started again by initk (its
#                           "-> running" line), and the desktop must not be
#                           restarted or end;
#   accountk, securityk     protected: `kill` refuses them, and initk logs
#                           no change for either.
# Then `shutdown` (/bin/shutdown, asking initk) typed in the same
# Terminal must stop the system cleanly -
# the desktop and the window took keys after all of that.
# (The protected services' own crash and restart are KTESTs:
# accounts_test.c and security_test.c kill them from the kernel.)
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
W=build/service-kill-test
TIMEOUT="${TIMEOUT:-120}"
ISO="${ISO:-build/kovalen-satarw.iso}"
[ -f "$ISO" ] || { echo "error: $ISO is missing (make $ISO)" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
MKFS="$(command -v mkfs.fat || command -v /sbin/mkfs.fat || command -v /usr/sbin/mkfs.fat || true)"
[ -n "$MKFS" ] || { echo "error: mkfs.fat is not installed (dosfstools)" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
mkdir -p "$W"
rm -f "$W"/*.ppm "$W/serial.log" "$W/monitor" "$W/disk.img"
LOG="$W/serial.log"
SOCK="$W/monitor"
PASSWORD=secret12
truncate -s 64M "$W/disk.img" && "$MKFS" -F 32 -n KILLTEST "$W/disk.img" >/dev/null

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
# A Terminal, from the Run dialog.
key meta_l-r
sleep 2
type terminal
sleep 6
screendump $W/terminal.ppm
# The services initk may restart.
type kill netk
expect initk: netk: ready -> waiting to restart
expect initk: netk: starting -> ready
sleep 3
type kill diskk
expect initk: diskk: ready -> waiting to restart
expect initk: diskk: starting -> ready
sleep 3
type kill sessionk
expect initk: sessionk: ready -> waiting to restart
expect initk: sessionk: starting -> ready
sleep 3
# The protected ones: refused.
type kill accountk
type kill securityk
sleep 3
screendump $W/after.ppm
# The same Terminal still takes keys: switch the computer off from it.
type shutdown
expect initk: every service stopped
STEPS

echo "==> Killing services while the desktop runs"
timeout $((TIMEOUT * 12)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
    -cdrom "$ISO" -boot d -vga std -display none -no-reboot -nic user,model=e1000 \
    -drive "file=$W/disk.img,if=none,id=d,format=raw" -device ahci,id=ahci \
    -device ide-hd,drive=d,bus=ahci.0 \
    -serial "file:$LOG" -monitor "unix:$SOCK,server,nowait" >"$W/qemu.txt" 2>&1 &
qemu=$!
verdict=""
why=$(python3 tests/console-drive.py "$SOCK" "$LOG" "$W/steps" "$TIMEOUT" 2>&1) || verdict="FAIL: $why"
sleep 3
kill "$qemu" 2>/dev/null
wait "$qemu" 2>/dev/null
t=$(sed 's/\x1b\[[0-9;=?]*[a-zA-Z]//g' "$LOG" | tr -s ' \r' ' ')
if [ -z "$verdict" ]; then
    if grep -q "PANIC" <<<"$t"; then
        verdict="FAIL: the kernel panicked"
    elif [ "$(grep -c "Session: the desktop is ready" <<<"$t")" != 1 ]; then
        verdict="FAIL: the desktop was started again"
    elif grep -q "initk: accountk: ready -> waiting\|initk: securityk: ready -> waiting" <<<"$t"; then
        verdict="FAIL: a protected service was stopped"
    else
        verdict=PASS
    fi
fi
echo "$verdict"
if [ "$verdict" = PASS ]; then
    echo "==> KILLED SERVICES CAME BACK AND THE DESKTOP KEPT WORKING (log and screens in $W/)"
    exit 0
fi
echo "==> THE SERVICE KILL TEST FAILED (log and screens in $W/)"
exit 1
