#!/usr/bin/env bash
# =============================================================================
# boot-policy-test.sh - the boot policy (src/boot/boot_policy.h), end to end:
# changed boot sticks booted in QEMU, each checked against the policy.
#
#   tests/boot-policy-test.sh        (make test-boot-policy; after `make
#                                     release` and `make kovalen.iso`)
#
# Each case copies a staged stick (build/iso_root-kovalen-release, or the
# development one, build/iso_root-kovalen), changes it as someone with the
# stick in another computer could, packs it again (pack_iso.sh
# PACK_REUSE=1) and boots it by BIOS:
#
#   release-clean      nothing changed                   policy met, login screen
#   release-optional   /boot/bin/hello changed           met without it, login screen
#   release-kernel     /boot/kernel.elf changed          rescue console
#   release-critical   /boot/bin/desktop changed         rescue console
#   release-service    a service file changed            rescue console
#   release-missing    the desktop not loaded            rescue console
#   release-no-list    the list of hashes not loaded     rescue console, and
#                                                        every file left out
#   release-rewritten  desktop changed AND its line in
#                      the list rewritten to match       rescue console (the list
#                                                        is not the kernel's own)
#   release-alias      the desktop loaded once more as
#                      /boot/desktop (found as /bin too) rescue console
#   release-selftest   the boot menu says selftest       ignored, login screen
#   release-damaged    a line of the list damaged        rescue console
#   release-loosen     desktop changed, and the boot
#                      menu says bootpolicy=development  rescue console (ignored)
#   dev-critical       development stick, desktop
#                      changed                           boots on; "a release
#                                                        build would have stopped"
#   dev-tightened      development stick, desktop
#                      changed, bootpolicy=release       rescue console
#
# Limine checks every file against the hash after its path in limine.conf
# and refuses a changed one before the kernel runs - that is tested by
# tests/secureboot-test.sh. Here the KERNEL's own check is tested, so each
# changed file's hash is also taken out of limine.conf, as someone at the
# boot menu could (PLAN.md K131) or a stick without Secure Boot allows. A
# BIOS start reads limine.conf from the stick unchecked (the config's
# enrolled hash is in the EFI program only), so that is how the sticks
# boot.
#
# A rescue case passes when the kernel says "Init: not started", the
# rescue console takes over with the expected reason, its login prompt is
# shown, and initk never started. A boot-on case passes when the login
# screen started and the rescue console did not.
#
# Options: JOBS=n (machines at once, default CPU count, max 4),
#          TIMEOUT=s (seconds per machine, default 150).
# Exit status 0 only if every case passed.
# =============================================================================
set -u

W=build/boot-policy-test
RELEASE_ROOT=build/iso_root-kovalen-release
DEV_ROOT=build/iso_root-kovalen
TIMEOUT="${TIMEOUT:-150}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
[ "$JOBS" -gt 4 ] && JOBS=4
export MTOOLS_SKIP_CHECK=1

for d in "$RELEASE_ROOT" "$DEV_ROOT"; do
    [ -f "$d/boot/limine/efiboot.img" ] ||
        { echo "error: $d is missing - run 'make release kovalen.iso'" >&2; exit 2; }
done
for tool in qemu-system-x86_64 xorriso b2sum; do
    command -v "$tool" >/dev/null || { echo "error: $tool is not installed" >&2; exit 2; }
done
rm -rf "$W"
mkdir -p "$W"
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)

# --- changing a stick ---------------------------------------------------------

# unhash STICK PATH: take PATH's hash out of every line of limine.conf.
unhash() {
    local conf="$1/boot/limine/limine.conf" path="$2"
    sed -i -E "s|(boot\\(\\):${path//./\\.})#[0-9a-f]{128}|\\1|" "$conf"
    grep -q "boot():$path#" "$conf" && { echo "unhash: $path still hashed" >&2; return 1; }
    return 0
}

# change STICK PATH: one byte more at the end of the file (an ELF program
# or a picture still loads), and its hash out of limine.conf.
change() {
    printf 'x' >> "$1$2" && unhash "$1" "$2"
}

# unload STICK PATH: the boot loader is no longer told to load PATH.
unload() {
    # (% as sed's delimiter: with |, \| would mean a bar, not "or".)
    sed -i "\\%module_path: boot():$2\\(#\\|\$\\)%d" "$1/boot/limine/limine.conf"
    ! grep -q "module_path: boot():$2\\(#\\|\$\\)" "$1/boot/limine/limine.conf" ||
        { echo "unload: $2 is still loaded" >&2; return 1; }
}

# relist STICK PATH: PATH's line in the list made to match the file as it
# is now, as whoever changed it could; the list's hash out of limine.conf.
relist() {
    local list="$1/boot/limine/hashes.b2" hash
    hash=$(b2sum < "$1$2" | cut -d' ' -f1)
    sed -i -E "s%^[0-9a-f]{128}(  ${2//./\\.})\$%${hash}\\1%" "$list"
    grep -q "^$hash  $2\$" "$list" || { echo "relist: $2 not rewritten" >&2; return 1; }
    unhash "$1" /boot/limine/hashes.b2
}

# alias STICK PATH AS: PATH loaded a second time, from AS.
alias_module() {
    cp "$1$2" "$1$3" &&
    awk -v line="    module_path: boot():$3" '{ print } /^[ \t]*path:[ \t]*boot\(\):\/boot\/kernel\.elf/ { print line }' \
        "$1/boot/limine/limine.conf" > "$1/boot/limine/limine.conf.new" &&
        mv "$1/boot/limine/limine.conf.new" "$1/boot/limine/limine.conf"
}

# option STICK WORD: the first entry's command line gets WORD.
option() {
    awk -v word="$2" '{ print } !done && /^    protocol: limine$/ { print "    cmdline: " word; done = 1 }' \
        "$1/boot/limine/limine.conf" > "$1/boot/limine/limine.conf.new" &&
        mv "$1/boot/limine/limine.conf.new" "$1/boot/limine/limine.conf"
}

# make_case NAME FROM: a copy of FROM to change.
make_case() {
    rm -rf "${W:?}/$1"
    cp -a "$2" "$W/$1"
}

pack() {
    LIMINE_DIR=limine SHIM_DIR=shim PACK_REUSE=1 PACK_QUIET=1 \
        tools/secureboot/pack_iso.sh "$W/$1" "$W/$1.iso" >/dev/null 2>"$W/$1.pack.txt"
}

# --- the cases ------------------------------------------------------------------
# name | stick | expect: "boot:<line>" or "rescue:<reason words>" | change commands
CASES=(
"release-clean    |release|boot:Boot policy: release - met: every boot file matched"
"release-optional |release|boot:Boot policy: release - met without 1 optional file"
"release-kernel   |release|rescue:the kernel (/boot/kernel.elf) does not match its hash"
"release-critical |release|rescue:the critical file /boot/bin/desktop does not match its hash"
"release-service  |release|rescue:the critical file /boot/res/services/sessionk.conf does not match"
"release-missing  |release|rescue:the critical file /boot/bin/desktop is missing"
"release-no-list  |release|rescue:there is no list of hashes on the boot stick"
"release-damaged  |release|rescue:the list of hashes is damaged (line 3"
"release-rewritten|release|rescue:the list of hashes on the boot stick is not the one this kernel was built with"
"release-alias    |release|rescue:the critical file /boot/desktop is not in the list of hashes"
"release-selftest |release|boot:Tests: 'selftest' ignored - a release build does not run the kernel tests"
"release-loosen   |release|rescue:the critical file /boot/bin/desktop does not match its hash"
"dev-critical     |dev    |boot:a release build would have stopped at the rescue console here: the critical file /boot/bin/desktop"
"dev-tightened    |dev    |rescue:the critical file /boot/bin/desktop does not match its hash"
)

prepare() {
    local name="$1" stick="$2"
    local root; root=$([ "$stick" = release ] && echo "$RELEASE_ROOT" || echo "$DEV_ROOT")
    make_case "$name" "$root" || return 1
    local s="$W/$name"
    case "$name" in
    release-clean)    ;;
    release-optional) change "$s" /boot/bin/hello ;;
    release-kernel)   change "$s" /boot/kernel.elf ;;
    release-critical) change "$s" /boot/bin/desktop ;;
    release-service)  change "$s" /boot/res/services/sessionk.conf ;;
    release-missing)  unload "$s" /boot/bin/desktop ;;
    release-no-list)  unload "$s" /boot/limine/hashes.b2 ;;
    release-damaged)  sed -i '3s/^./Z/' "$s/boot/limine/hashes.b2" &&
                      unhash "$s" /boot/limine/hashes.b2 ;;
    release-rewritten) change "$s" /boot/bin/desktop && relist "$s" /boot/bin/desktop ;;
    release-alias)    alias_module "$s" /boot/bin/desktop /boot/desktop ;;
    release-selftest) option "$s" selftest ;;
    release-loosen)   change "$s" /boot/bin/desktop && option "$s" bootpolicy=development ;;
    dev-critical)     change "$s" /boot/bin/desktop ;;
    dev-tightened)    change "$s" /boot/bin/desktop && option "$s" bootpolicy=release ;;
    *) echo "unknown case $name" >&2; return 1 ;;
    esac
}

trim() { local s="$1"; s="${s#"${s%%[![:space:]]*}"}"; echo "${s%"${s##*[![:space:]]}"}"; }

# run_case LINE: prepares, boots and judges one case; prints PASS or FAIL.
run_case() {
    IFS='|' read -r name stick expect <<< "$1"
    name=$(trim "$name"); stick=$(trim "$stick"); expect=$(trim "$expect")
    if ! prepare "$name" "$stick" || ! pack "$name"; then
        echo "FAIL $name: the stick could not be made ($(head -c 300 "$W/$name.pack.txt" 2>/dev/null))"
        return
    fi
    rm -rf "${W:?}/$name"                       # the ISO holds it now
    local log="$W/$name.log"
    qemu-system-x86_64 "${ACCEL[@]}" -m 1G -cdrom "$W/$name.iso" -boot d -display none \
        -no-reboot -serial "file:$log" -monitor none -nic none >/dev/null 2>"$W/$name.qemu.txt" &
    local qemu=$! verdict="" started=$SECONDS
    local kind="${expect%%:*}" text="${expect#*:}"
    while [ -z "$verdict" ]; do
        sleep 1
        if ! kill -0 "$qemu" 2>/dev/null; then
            verdict="FAIL: the machine stopped ($(head -c 200 "$W/$name.qemu.txt"))"
            break
        fi
        [ -f "$log" ] || continue
        if grep -aq "KERNEL CRASH\|Kernel panic" "$log"; then
            verdict="FAIL: kernel crash - $(grep -a -m1 -A2 'KERNEL CRASH\|Kernel panic' "$log" | tr '\n' ' ')"
        elif [ "$kind" = rescue ]; then
            if grep -aq "Session: login screen started\|initk: process 1" "$log"; then
                verdict="FAIL: the services started - $(grep -a -m1 'Boot policy:' "$log")"
            elif grep -aq "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" && grep -aq "login:" "$log"; then
                if ! grep -a "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" | grep -aqF "release boot policy: $text"; then
                    verdict="FAIL: wrong reason - $(grep -a -m1 'Rescue: THE RESCUE' "$log")"
                elif ! grep -aq "Init: not started - the release boot policy was not met" "$log"; then
                    verdict="FAIL: no 'Init: not started' line"
                elif [ "$name" = release-no-list ] && ! grep -aq "Boot files: all [0-9]* left out" "$log"; then
                    verdict="FAIL: the unchecked files were not left out"
                elif [ "$name" = release-loosen ] && ! grep -aq "'bootpolicy=development' ignored" "$log"; then
                    verdict="FAIL: the ignored bootpolicy=development was not reported"
                else
                    verdict="PASS"
                fi
            fi
        else
            if grep -aq "Rescue: THE RESCUE" "$log"; then
                verdict="FAIL: the rescue console opened - $(grep -a -m1 'Rescue: THE RESCUE' "$log")"
            elif grep -aq "Session: login screen started\|Session: console, because" "$log"; then
                if grep -aqF "$text" "$log"; then
                    verdict="PASS"
                else
                    verdict="FAIL: booted, but no line \"$text\" - $(grep -a -m1 'Boot policy:' "$log")"
                fi
            fi
        fi
        [ -z "$verdict" ] && [ $((SECONDS - started)) -ge "$TIMEOUT" ] &&
            verdict="FAIL: no decision in ${TIMEOUT}s - $(grep -a -m1 'Boot policy:' "$log")"
    done
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    rm -f "$W/$name.iso"
    if [ "$verdict" = PASS ]; then
        echo "PASS $name: $(grep -a -m1 -o 'Boot policy: [^.]*' "$log" | tail -n 1 | cut -c1-110)"
    else
        echo "FAIL $name: $verdict"
    fi
}

echo "==> Booting ${#CASES[@]} changed sticks, $JOBS at a time$([ ${#ACCEL[@]} = 0 ] && echo ' (no KVM: slow)')"
running=0
for c in "${CASES[@]}"; do
    run_case "$c" > "$W/$(trim "${c%%|*}").result" &
    running=$((running + 1))
    if [ "$running" -ge "$JOBS" ]; then
        wait -n
        running=$((running - 1))
    fi
done
wait

failed=0
for c in "${CASES[@]}"; do
    r="$W/$(trim "${c%%|*}").result"
    cat "$r"
    grep -q '^PASS' "$r" || failed=$((failed + 1))
done
echo
if [ "$failed" = 0 ]; then
    echo "==> ALL ${#CASES[@]} STICKS BEHAVED AS THE POLICY SAYS (logs in $W/)"
    exit 0
fi
echo "==> $failed OF ${#CASES[@]} CASES FAILED (logs in $W/)"
exit 1
