# =============================================================================
# stick-lib.sh - changed boot sticks, booted in QEMU and judged by their
# serial log. Sourced by tests/boot-policy-test.sh and
# tests/boot-stage-test.sh, which set W (their work folder) and define
#
#   CASES=( "name | stick | expect | also" ... )
#       stick   release (build/iso_root-kovalen-release) or dev
#               (build/iso_root-kovalen): the staged stick to copy
#       expect  boot:<line>      the services start (login screen or the
#                                console), no rescue console, and <line>
#                                is in the log
#               rescue:<reason>  the rescue console takes over, with
#                                "<reason>" in its line (the start of it),
#                                and initk never starts
#               locked:<reason>  as rescue, but a release build with no
#                                account service it may trust: the console
#                                stays locked and never asks for a login
#               initrescue:<reason>  initk starts, then hands over to the
#                                rescue console with "<reason>" in its
#                                line; the login screen never starts
#               crash:<text>     a kernel crash report with <text> in it
#       also    (optional) more lines the log must hold, separated by " && "
#   prepare NAME STICK-FOLDER    changes the copy for case NAME
#   machine NAME                 (optional) prints more QEMU arguments for
#                                case NAME, one per line: devices it needs
#                                (a disk controller, network cards). With
#                                a -nic among them, the machine's own
#                                "-nic none" is left out.
#
# then call run_all. Options: ONLY=name,name (just those cases), JOBS=n
# (machines at once, default CPU count, max 4), TIMEOUT=s (seconds per machine, default 150). A script
# may set QEMU_SMP (processors per machine, default 1) before run_all.
# =============================================================================

RELEASE_ROOT=build/iso_root-kovalen-release
DEV_ROOT=build/iso_root-kovalen
TIMEOUT="${TIMEOUT:-150}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
[ "$JOBS" -gt 4 ] && JOBS=4
export MTOOLS_SKIP_CHECK=1
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)

# stick_lib_check: the staged sticks and the tools are there; W is empty.
stick_lib_check() {
    for d in "$RELEASE_ROOT" "$DEV_ROOT"; do
        [ -f "$d/boot/limine/efiboot.img" ] ||
            { echo "error: $d is missing - run 'make release kovalen.iso'" >&2; exit 2; }
    done
    for tool in qemu-system-x86_64 xorriso b2sum; do
        command -v "$tool" >/dev/null || { echo "error: $tool is not installed" >&2; exit 2; }
    done
    rm -rf "${W:?}"
    mkdir -p "$W"
}

# --- changing a stick -----------------------------------------------------------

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

# alias_module STICK PATH AS: PATH loaded a second time, from AS.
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

# --- booting and judging --------------------------------------------------------

trim() { local s="$1"; s="${s#"${s%%[![:space:]]*}"}"; echo "${s%"${s##*[![:space:]]}"}"; }

# judge LOG KIND TEXT: a verdict once the log decides, else "".
judge() {
    local log="$1" kind="$2" text="$3"
    if [ "$kind" != crash ] && grep -aq "KERNEL CRASH\|Kernel panic" "$log"; then
        echo "FAIL: kernel crash - $(grep -a -m1 -A2 'KERNEL CRASH\|Kernel panic' "$log" | tr '\n' ' ')"
        return
    fi
    case "$kind" in
    crash)
        if grep -aq "KERNEL CRASH" "$log"; then
            # The report is a few lines: give it a moment to be written.
            sleep 2
            if grep -aqF "$text" "$log"; then echo PASS
            else echo "FAIL: crashed, but not with \"$text\" - $(grep -a -m1 -A3 'KERNEL CRASH' "$log" | tr '\n' ' ')"
            fi
        elif grep -aq "Session: login screen started\|initk: process 1\|Rescue: THE RESCUE" "$log"; then
            echo "FAIL: the boot went on, expected a crash report"
        fi ;;
    rescue)
        if grep -aq "Session: login screen started\|initk: process 1" "$log"; then
            echo "FAIL: the services started"
        elif grep -aq "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" && grep -aq "login:" "$log"; then
            if grep -a "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" | grep -aqF ": $text"; then
                echo PASS
            else
                echo "FAIL: wrong reason - $(grep -a -m1 'Rescue: THE RESCUE' "$log")"
            fi
        fi ;;
    initrescue)
        if grep -aq "Session: login screen started" "$log"; then
            echo "FAIL: the login screen started"
        elif grep -aq "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" && grep -aq "login:" "$log"; then
            if ! grep -aq "initk: process [0-9]*, the service manager" "$log"; then
                echo "FAIL: initk never started"
            elif grep -a "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" | grep -aqF "$text"; then
                echo PASS
            else
                echo "FAIL: wrong reason - $(grep -a -m1 'Rescue: THE RESCUE' "$log")"
            fi
        fi ;;
    locked)
        # A release rescue with no account service it may trust: the
        # console says why and stays locked (no password can be checked).
        if grep -aq "Session: login screen started\|initk: process 1" "$log"; then
            echo "FAIL: the services started"
        elif grep -aq "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" &&
             grep -aq "console stays locked" "$log"; then
            if grep -aq "login:" "$log"; then
                echo "FAIL: the console asked for a login with no account service"
            elif grep -a "Rescue: THE RESCUE CONSOLE TAKES OVER" "$log" | grep -aqF ": $text"; then
                echo PASS
            else
                echo "FAIL: wrong reason - $(grep -a -m1 'Rescue: THE RESCUE' "$log")"
            fi
        fi ;;
    boot)
        if grep -aq "Rescue: THE RESCUE" "$log"; then
            echo "FAIL: the rescue console opened - $(grep -a -m1 'Rescue: THE RESCUE' "$log")"
        elif grep -aq "Session: login screen started\|Session: console, because" "$log"; then
            if grep -aqF "$text" "$log"; then echo PASS
            else echo "FAIL: booted, but no line \"$text\""
            fi
        fi ;;
    *) echo "FAIL: unknown expectation '$kind'" ;;
    esac
}

pack() {
    LIMINE_DIR=limine SHIM_DIR=shim PACK_REUSE=1 PACK_QUIET=1 \
        tools/secureboot/pack_iso.sh "$W/$1" "$W/$1.iso" >/dev/null 2>"$W/$1.pack.txt"
}

# run_case LINE: prepares, boots and judges one case; prints PASS or FAIL.
run_case() {
    local name stick expect also
    IFS='|' read -r name stick expect also <<< "$1"
    name=$(trim "$name"); stick=$(trim "$stick"); expect=$(trim "$expect"); also=$(trim "${also:-}")
    local root; root=$([ "$stick" = release ] && echo "$RELEASE_ROOT" || echo "$DEV_ROOT")
    rm -rf "${W:?}/$name"
    if ! cp -a "$root" "$W/$name" || ! prepare "$name" "$W/$name" || ! pack "$name"; then
        echo "FAIL $name: the stick could not be made ($(head -c 300 "$W/$name.pack.txt" 2>/dev/null))"
        return
    fi
    rm -rf "${W:?}/$name"                       # the ISO holds it now
    local log="$W/$name.log"
    local extra=() nic=(-nic none) a
    if declare -F machine >/dev/null; then
        while IFS= read -r a; do [ -n "$a" ] && extra+=("$a"); done < <(machine "$name")
    fi
    for a in "${extra[@]}"; do [ "$a" = -nic ] && nic=(); done
    qemu-system-x86_64 "${ACCEL[@]}" -m 1G -smp "${QEMU_SMP:-1}" -cdrom "$W/$name.iso" -boot d -display none \
        -no-reboot -serial "file:$log" -monitor none "${nic[@]}" "${extra[@]}" \
        >/dev/null 2>"$W/$name.qemu.txt" &
    local qemu=$! verdict="" started=$SECONDS
    local kind="${expect%%:*}" text="${expect#*:}"
    while [ -z "$verdict" ]; do
        sleep 1
        if ! kill -0 "$qemu" 2>/dev/null; then
            # A crash report may stop the machine: judge what it wrote.
            [ -f "$log" ] && verdict=$(judge "$log" "$kind" "$text")
            [ -z "$verdict" ] && verdict="FAIL: the machine stopped ($(head -c 200 "$W/$name.qemu.txt"))"
            break
        fi
        [ -f "$log" ] && verdict=$(judge "$log" "$kind" "$text")
        [ -z "$verdict" ] && [ $((SECONDS - started)) -ge "$TIMEOUT" ] &&
            verdict="FAIL: no decision in ${TIMEOUT}s - $(grep -a 'Boot stage\|Boot policy' "$log" | tail -n 1)"
    done
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    rm -f "$W/$name.iso"
    local line rest="$also" first=""
    while [ "$verdict" = PASS ] && [ -n "$rest" ]; do
        line="${rest%% && *}"
        [ "$line" = "$rest" ] && rest="" || rest="${rest#* && }"
        line=$(trim "$line")
        if [ "${line#NOT }" != "$line" ]; then  # "NOT text": must not appear
            ! grep -aqF -- "${line#NOT }" "$log" ||
                verdict="FAIL: a line \"${line#NOT }\" - $(grep -a -m1 -F -- "${line#NOT }" "$log" | cut -c1-120)"
            continue
        fi
        [ -z "$first" ] && first="$line"
        grep -aqF -- "$line" "$log" || verdict="FAIL: no line \"$line\""
    done
    if [ "$verdict" = PASS ]; then
        echo "PASS $name: $(grep -a -m1 -oF -- "${first:-$text}" "$log" | cut -c1-110)"
    else
        echo "FAIL $name: $verdict"
    fi
}

# run_all: every case in CASES, JOBS at a time; exit status 0 if all passed.
run_all() {
    if [ -n "${ONLY:-}" ]; then         # ONLY=name,name: just those cases
        local kept=() c
        for c in "${CASES[@]}"; do
            [[ ",$ONLY," == *",$(trim "${c%%|*}"),"* ]] && kept+=("$c")
        done
        CASES=("${kept[@]}")
    fi
    echo "==> Booting ${#CASES[@]} changed sticks, $JOBS at a time$([ ${#ACCEL[@]} = 0 ] && echo ' (no KVM: slow)')"
    local running=0 c
    for c in "${CASES[@]}"; do
        run_case "$c" > "$W/$(trim "${c%%|*}").result" &
        running=$((running + 1))
        if [ "$running" -ge "$JOBS" ]; then
            wait -n
            running=$((running - 1))
        fi
    done
    wait
    local failed=0 r
    for c in "${CASES[@]}"; do
        r="$W/$(trim "${c%%|*}").result"
        cat "$r"
        grep -q '^PASS' "$r" || failed=$((failed + 1))
    done
    echo
    if [ "$failed" = 0 ]; then
        echo "==> ALL ${#CASES[@]} STICKS BEHAVED AS EXPECTED (logs in $W/)"
        return 0
    fi
    echo "==> $failed OF ${#CASES[@]} CASES FAILED (logs in $W/)"
    return 1
}
