#!/usr/bin/env bash
# =============================================================================
# randomness-shots.sh - pictures of "your own randomness" for a person to
# look at: the login screen's line while the random generator is not ready
# (its bar empty, then part-filled by mouse movement), the `random`
# command, and Settings > Security's section before, during and after
# training.
#
#   make kovalen.iso build/kovalen-random.iso
#   flock /tmp/kovalen-qemu.lock tests/randomness-shots.sh
#
# Two boots, one after the other:
#   1. build/kovalen-random.iso: the normal image started with
#      random.trust_cpu=off random.trust_jitter=off, so the generator is
#      NOT ready until input earns 256 bits (QEMU's default processor has
#      no RDSEED anyway): the login screen with its line, before and after
#      the mouse moved for a while. (Logging in there waits for a ready
#      generator: the new password's salt - see PLAN.md's debt rows.)
#   2. kovalen.iso (the boot's timing jitter makes it ready): log in, the
#      `random` command in a terminal, then Settings > Security: the
#      section, "Add my randomness", the area while the mouse moves and
#      keys are pressed, and the end.
# Keys and mouse movements go in through QEMU's monitor (console-drive.py;
# `wiggle` moves the mouse at irregular gaps, as a person would - QEMU's
# PS/2 timing is coarser than a person's hand, so it earns less than a
# person would). Pictures: build/randomness-shots/*.png (not committed).
# Options: TIMEOUT=s (per step, default 120).
# =============================================================================
set -u
W=build/randomness-shots
TIMEOUT="${TIMEOUT:-120}"
for iso in build/kovalen-random.iso kovalen.iso; do
    [ -f "$iso" ] || { echo "error: $iso is missing (make kovalen.iso build/kovalen-random.iso)" >&2; exit 2; }
done
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 2; }
command -v python3 >/dev/null || { echo "error: python3 is not installed" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
mkdir -p "$W"
find "$W" -maxdepth 1 -type f \( -name '*.ppm' -o -name '*.png' -o -name '*.log' \
    -o -name 'monitor-*' -o -name 'steps-*' \) -delete
PASSWORD=secret12
verdict=PASS

# boot NAME ISO: run the steps in $W/steps-NAME on ISO.
boot() {
    local name=$1 iso=$2 log="$W/serial-$1.log" sock="$W/monitor-$1"
    echo "==> $name ($iso)"
    timeout $((TIMEOUT * 10)) qemu-system-x86_64 "${ACCEL[@]}" -m 2G -smp 2 \
        -cdrom "$iso" -boot d -vga std -display none -no-reboot -nic none \
        -machine vmport=off \
        -serial "file:$log" -monitor "unix:$sock,server,nowait" >"$W/qemu-$name.log" 2>&1 &
    local qemu=$!
    local why
    why=$(python3 tests/console-drive.py "$sock" "$log" "$W/steps-$name" "$TIMEOUT" 2>&1) ||
        verdict="FAIL: $name: $why"
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    grep -aq "PANIC" "$log" && verdict="FAIL: $name: the kernel panicked"
    grep -a "Random:" "$log" | head -8
}

cat > "$W/steps-login" <<STEPS
expect Session: login screen started
sleep 4
# The line is the sign-in's (the first stage shows only Log in and the
# corner row): Enter opens it.
key ret
sleep 1
screendump $W/login-not-ready-empty.ppm
# The mouse only (a key would go into the name field): part of the bar.
wiggle 60
sleep 1
screendump $W/login-not-ready.ppm
STEPS

cat > "$W/steps-settings" <<STEPS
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
key meta_l-up
sleep 2
type random
sleep 3
screendump $W/terminal-random.ppm
key ctrl-q
sleep 2
key meta_l-r
sleep 2
type settings security
sleep 6
key meta_l-up
sleep 3
key pgdn
sleep 1
key pgdn
sleep 1
key pgdn
sleep 2
screendump $W/settings-before.ppm
# "Add my randomness": the page's first control.
key tab
sleep 1
key spc
sleep 2
screendump $W/settings-training-start.ppm
# Into the area, then move about and type.
monitor mouse_move 0 120
wiggle 25 keys
screendump $W/settings-during.ppm
# Done, by the keyboard: Tab to it, Space.
key tab
sleep 1
key spc
sleep 3
screendump $W/settings-after.ppm
STEPS

boot login build/kovalen-random.iso
boot settings kovalen.iso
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
