#!/usr/bin/env bash
# =============================================================================
# boot-menu-test.sh - what someone at the keyboard can do at the boot menu
# (PLAN.md K131): a release stick's Limine menu has no editor - `e` on an
# entry and `b` (a blank entry of one's own) do nothing, the menu doesn't
# offer them, and Enter boots the entry as it is. A development stick
# keeps the editor (its recovery options are typed there).
#
#   tests/boot-menu-test.sh      (make test-boot-menu; after `make release`
#                                 and `make kovalen.iso`)
#
# Each stick is booted twice: by a BIOS (SeaBIOS: Limine's BIOS loader) and
# by UEFI (OVMF without Secure Boot: shim, then Limine's EFI loader - how
# the Legion starts it). Keys go in through QEMU's monitor; Limine's menu
# and messages are read from the serial line.
#
# Neither boot has Secure Boot, so the release kernel must also warn that
# its signature went unchecked (K131); the development kernel must not.
# The development stick's check stands on today's Limine: `e` stops with
# "Entry is too big to be edited" (K132). When the editor opens again,
# this test is to look for the editor instead.
# Options: TIMEOUT=s (seconds per boot, default 150).
# =============================================================================
set -u
W=build/boot-menu-test
TIMEOUT="${TIMEOUT:-150}"
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"

for f in kovalen.iso kovalen-release.iso; do
    [ -f "$f" ] || { echo "error: $f is missing (make kovalen.iso; make release)" >&2; exit 2; }
done
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
UEFI=1
if [ ! -f "$OVMF_CODE" ] || [ ! -f "$OVMF_VARS" ]; then
    echo "note: no OVMF ($OVMF_CODE): the UEFI boots are skipped" >&2
    UEFI=0
fi
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
mkdir -p "$W"

# The serial log without the screen-drawing escape codes.
text() { sed 's/\x1b\[[0-9;=?]*[a-zA-Z]//g' "$1" 2>/dev/null | tr -s ' \r' ' '; }

# keys SOCKET LOG KEY...: wait for the menu's countdown in LOG, then send
# each KEY (a QEMU sendkey name) 3 s apart.
keys() {
    python3 - "$@" <<'PY'
import os, re, socket, sys, time
sock, log, keys = sys.argv[1], sys.argv[2], sys.argv[3:]
end = time.time() + 120
while not os.path.exists(sock) and time.time() < end:
    time.sleep(0.1)
s = socket.socket(socket.AF_UNIX)
s.connect(sock)
def menu_shown():
    try:
        data = open(log, 'rb').read()
    except OSError:
        return False
    return b'Booting automatically' in re.sub(rb'\x1b\[[0-9;=?]*[a-zA-Z]', b'', data)
while not menu_shown():
    if time.time() > end:
        sys.exit("no boot menu within 120 s")
    time.sleep(0.05)
for k in keys:
    s.send(('sendkey %s\n' % k).encode())
    time.sleep(3)
PY
}

# run NAME ISO FIRMWARE(bios|uefi) KIND(dev|release)
run() {
    local name="$1" iso="$2" fw="$3" kind="$4"
    local log="$W/$name.log" sock="$W/$name.monitor" firmware=()
    rm -f "$log" "$sock"
    if [ "$fw" = uefi ]; then
        cp "$OVMF_VARS" "$W/$name.vars"
        firmware=(-machine q35 -drive "if=pflash,format=raw,unit=0,readonly=on,file=$OVMF_CODE"
                  -drive "if=pflash,format=raw,unit=1,file=$W/$name.vars")
    fi
    timeout "$TIMEOUT" qemu-system-x86_64 "${ACCEL[@]}" "${firmware[@]}" -m 1G \
        -drive "file=$iso,format=raw,if=none,id=stick,snapshot=on" \
        -device qemu-xhci -device usb-storage,drive=stick,bootindex=0 \
        -display none -no-reboot -nic none -serial "file:$log" \
        -monitor "unix:$sock,server,nowait" >"$W/$name.qemu.txt" 2>&1 &
    local qemu=$! verdict="" why
    if [ "$kind" = dev ]; then
        why=$(keys "$sock" "$log" e 2>&1) || verdict="FAIL: $why"
    else
        # e and b ask for the editor; ret boots the entry (a key stopped
        # the countdown).
        why=$(keys "$sock" "$log" e b ret 2>&1) || verdict="FAIL: $why"
        local end=$((SECONDS + TIMEOUT))
        while [ -z "$verdict" ] && ! text "$log" | grep -q "Verified boot: this release\|Session:"; do
            if [ $SECONDS -ge $end ] || ! kill -0 "$qemu" 2>/dev/null; then
                verdict="FAIL: no release boot after Enter"
                break
            fi
            sleep 1
        done
    fi
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    rm -f "$sock" "$W/$name.vars"
    local t
    t=$(text "$log")
    if [ -z "$verdict" ]; then
        if [ "$kind" = dev ]; then
            if ! grep -q "E Edit" <<<"$t"; then
                verdict="FAIL: the development menu doesn't offer its editor"
            elif ! grep -q "Entry is too big to be edited" <<<"$t"; then
                verdict="FAIL: e did not reach the editor"
            elif grep -q "this release stick started without" <<<"$t"; then
                verdict="FAIL: a development stick warned about Secure Boot"
            else
                verdict=PASS
            fi
        else
            if grep -q "E Edit\|Blank Entry" <<<"$t"; then
                verdict="FAIL: the release menu offers an editor"
            elif grep -q "Entry is too big\|PANIC" <<<"$t"; then
                verdict="FAIL: e or b reached the editor"
            elif ! grep -q "Boot policy: release - met" <<<"$t"; then
                verdict="FAIL: the release boot didn't meet its policy"
            elif ! grep -q "Verified boot: this release stick started without a checked signature" <<<"$t"; then
                verdict="FAIL: no warning that this release boot had no Secure Boot"
            else
                verdict=PASS
            fi
        fi
    fi
    echo "$verdict $name"
}

echo "==> The boot menu at the keyboard: only a development stick can be edited"
run dev-bios kovalen.iso bios dev > "$W/dev-bios.result" &
run release-bios kovalen-release.iso bios release > "$W/release-bios.result" &
if [ "$UEFI" = 1 ]; then
    run dev-uefi kovalen.iso uefi dev > "$W/dev-uefi.result" &
    run release-uefi kovalen-release.iso uefi release > "$W/release-uefi.result" &
fi
wait
failed=0
for r in "$W"/*.result; do
    cat "$r"
    grep -q '^PASS' "$r" || failed=$((failed + 1))
done
rm -f "$W"/*.result
echo
if [ "$failed" = 0 ]; then
    echo "==> THE RELEASE MENU CAN'T BE EDITED (logs in $W/)"
    exit 0
fi
echo "==> $failed CASE(S) FAILED (logs in $W/)"
exit 1
