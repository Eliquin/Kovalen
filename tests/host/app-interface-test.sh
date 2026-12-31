#!/usr/bin/env bash
# =============================================================================
# app-interface-test.sh - the frozen app interface's check
# (tools/app_interface.py, docs/APPS-SDK.md section 1) tried on copies of
# the headers broken on purpose (G4).
#
#   tests/host/app-interface-test.sh <work folder>          (make host-tests)
#
# The untouched copy passes; an addition passes; each kind of break fails
# and names what broke: a number changed, a number gone, a structure that
# grew, a field moved. Without this, a check that silently passed
# everything would look exactly like a check that found nothing.
# =============================================================================
set -euo pipefail
WORK="${1:?usage: app-interface-test.sh WORK_FOLDER}"
failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }

fresh() {
    mkdir -p "$WORK"
    find "$WORK" -mindepth 1 -delete
    mkdir -p "$WORK/tools" "$WORK/src" "$WORK/user/wm" "$WORK/user/lib" \
             "$WORK/user/musl/overlay/arch/x86_64"
    cp tools/app_interface.py "$WORK/tools/"
    cp -r src/abi "$WORK/src/"
    cp user/wm/protocol.h "$WORK/user/wm/"
    # The start files' minor notes are checked against program.h (audit 14).
    cp user/lib/crt0.asm "$WORK/user/lib/"
    cp user/musl/overlay/arch/x86_64/crt_arch.h "$WORK/user/musl/overlay/arch/x86_64/"
}

# set_start_minors N: both start files' minor notes say N.
set_start_minors() {
    sed -i "s/^    dd [0-9]*\( *; KOVALEN_NOTE_ABI_MINOR\)/    dd $1\1/" "$WORK/user/lib/crt0.asm"
    sed -i "s/^\"\t\.long [0-9]* \\\\n\"\( *\/\* KOVALEN_NOTE_ABI_MINOR\)/\"\t.long $1 \\\\n\"\1/" \
        "$WORK/user/musl/overlay/arch/x86_64/crt_arch.h"
    grep -q "dd $1 .*KOVALEN_NOTE_ABI_MINOR" "$WORK/user/lib/crt0.asm" ||
        fail "test setup: crt0.asm's minor note not found"
    grep -q "long $1 .*KOVALEN_NOTE_ABI_MINOR" "$WORK/user/musl/overlay/arch/x86_64/crt_arch.h" ||
        fail "test setup: crt_arch.h's minor note not found"
}

# expect pass|fail WHAT [TEXT THE OUTPUT MUST NAME]
expect() {
    local want="$1" what="$2" name="${3:-}" out rc=0
    out=$(cd "$WORK" && python3 tools/app_interface.py check 2>&1) || rc=$?
    if [ "$want" = pass ] && [ $rc -ne 0 ]; then
        fail "$what: refused ($out)"
    elif [ "$want" = fail ] && [ $rc -eq 0 ]; then
        fail "$what: passed, but it breaks the interface"
    elif [ -n "$name" ] && ! grep -qF "$name" <<<"$out"; then
        fail "$what: refused without naming $name ($out)"
    fi
}

fresh
expect pass "the headers as they are"

fresh
sed -i 's/^#define SOCKET_RANDOM_MAX   256u/#define SOCKET_RANDOM_MAX   512u/' "$WORK/src/abi/socket.h"
grep -q 'SOCKET_RANDOM_MAX   512u' "$WORK/src/abi/socket.h" || fail "test setup: SOCKET_RANDOM_MAX not found"
expect fail "a number changed" SOCKET_RANDOM_MAX

fresh
sed -i '/^#define SOCKET_LIST /d' "$WORK/src/abi/socket.h"
expect fail "a number removed" SOCKET_LIST

fresh
sed -i 's/^    uint16_t reserved;          \/\* 0  /    uint16_t reserved; uint32_t more; \/* 0  /' "$WORK/src/abi/socket.h"
sed -i 's/_Static_assert(sizeof(struct socket_address) == 8,/_Static_assert(sizeof(struct socket_address) == 12,/' "$WORK/src/abi/socket.h"
expect fail "a structure grew" socket_address

fresh
python3 - "$WORK/src/abi/process.h" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
old = "    uint32_t uid;           /* PROCESS_SPAWN_SAME_ACCOUNT, or (root) an account */\n    uint32_t gid;\n"
new = "    uint32_t gid;\n    uint32_t uid;           /* PROCESS_SPAWN_SAME_ACCOUNT, or (root) an account */\n"
assert old in s, "test setup: process_spawn's fields not found"
open(p, "w").write(s.replace(old, new))
PY
expect fail "two fields swapped (same size)" process_spawn

fresh
printf '\n#define SOCKET_SOMETHING_NEW 99u\n' >> "$WORK/src/abi/socket.h"
expect pass "an addition"

# Audit 14: SYS_SECURITY's operations any program may call, and the
# agents', are in the interface (only the call's number was before).
fresh
shown=$(cd "$WORK" && python3 tools/app_interface.py show 2>&1)
for entry in "security_app.h:SECURITY_APP_CHECK 12" "security_app.h:SECURITY_STATUS 0" \
             "security_app.h:sizeof(struct security_status) 288" \
             "security_app.h:offsetof(struct security_app, gen) 40" \
             "agent.h:AGENT_SELF 75" "agent.h:AGENT_ASK 76"; do
    grep -qxF "$entry" <<<"$shown" || fail "not in the interface: $entry"
done
grep -q "^security.h:SECURITY_SERVICE_WAIT" <<<"$shown" && fail "the service's own operation is in the interface"

# Audit 14 (L16): initialiser macros (a GUID), macros of several
# arguments and strings over several lines are locked; once frozen, a
# change fails like any other. A #define of no kind the lock knows is
# named, never dropped without a word.
fresh
minor=$(sed -n 's/^#define KOVALEN_NOTE_ABI_MINOR  \([0-9]*\)u.*/\1/p' "$WORK/src/abi/program.h")
(cd "$WORK" && python3 tools/app_interface.py freeze-additions >/dev/null 2>&1)
if ls "$WORK/src/abi/interface/" | grep -q "^v1\.$((minor + 1))\.lock\$"; then
    # The minor note with it, in the program header and both start files
    # (the check wants all three to agree; with additions pending on a
    # working branch, this freeze makes a new lock - fresh review of
    # audit 14: the start files were left at the old minor and the test
    # failed whenever an addition was waiting).
    sed -i "s/^#define KOVALEN_NOTE_ABI_MINOR  ${minor}u/#define KOVALEN_NOTE_ABI_MINOR  $((minor + 1))u/" \
        "$WORK/src/abi/program.h"
    sed -i "s/^\(    dd \)${minor}\( *; KOVALEN_NOTE_ABI_MINOR\)/\1$((minor + 1))\2/" \
        "$WORK/user/lib/crt0.asm"
    sed -i "s/^\(\"\t\.long \)${minor}\( .*KOVALEN_NOTE_ABI_MINOR\)/\1$((minor + 1))\2/" \
        "$WORK/user/musl/overlay/arch/x86_64/crt_arch.h"
fi
expect pass "everything frozen"
saved="$WORK/disk.h.saved"
cp "$WORK/src/abi/disk.h" "$saved"
sed -i 's/^#define DISK_GUID_BASIC_DATA { 0xA2,/#define DISK_GUID_BASIC_DATA { 0xA3,/' "$WORK/src/abi/disk.h"
grep -q 'DISK_GUID_BASIC_DATA { 0xA3,' "$WORK/src/abi/disk.h" || fail "test setup: DISK_GUID_BASIC_DATA not found"
expect fail "an initialiser macro changed" DISK_GUID_BASIC_DATA
cp "$saved" "$WORK/src/abi/disk.h"
sed -i 's/^#define NET_IPV4(a, b, c, d) \\/#define NET_IPV4(d, c, b, a) \\/' "$WORK/src/abi/net.h"
grep -q '^#define NET_IPV4(d, c, b, a)' "$WORK/src/abi/net.h" || fail "test setup: NET_IPV4 not found"
expect fail "a macro of four arguments changed" "NET_IPV4(1, 2, 3, 4)"
fresh
printf '\n#define SOCKET_ODD_MACRO socket_odd_function()\n' >> "$WORK/src/abi/socket.h"
out=$(cd "$WORK" && python3 tools/app_interface.py check 2>&1) || true
grep -q "no kind the lock holds: .*socket.h:SOCKET_ODD_MACRO" <<<"$out" || fail "a #define it can't lock was not named ($out)"

# Audit 6: the kinds the check once let through, each in v1.1.lock now.
fresh
sed -i 's/^#define FILE_TIME_NOW       0x3FFFFFFFu/#define FILE_TIME_NOW       0x3FFFFFFDu/' "$WORK/src/abi/file.h"
grep -q 'FILE_TIME_NOW       0x3FFFFFFDu' "$WORK/src/abi/file.h" || fail "test setup: FILE_TIME_NOW not found"
expect fail "a hex number changed" FILE_TIME_NOW

fresh
sed -i 's/^#define WM_PORT_NAME        "desktop"/#define WM_PORT_NAME        "wm"/' "$WORK/user/wm/protocol.h"
grep -q 'WM_PORT_NAME        "wm"' "$WORK/user/wm/protocol.h" || fail "test setup: WM_PORT_NAME not found"
expect fail "a string changed" WM_PORT_NAME

fresh
sed -i 's/^#define MEMORY_MAP_FLAGS    (MEMORY_SHARED | MEMORY_PRIVATE/#define MEMORY_MAP_FLAGS    (MEMORY_PRIVATE/' "$WORK/src/abi/memory.h"
grep -q 'MEMORY_MAP_FLAGS    (MEMORY_PRIVATE' "$WORK/src/abi/memory.h" || fail "test setup: MEMORY_MAP_FLAGS not found"
expect fail "a mask over two lines changed" MEMORY_MAP_FLAGS

fresh
sed -i 's/(-1200 - (int)(signal))/(-1300 - (int)(signal))/' "$WORK/src/abi/signal.h"
grep -q '(-1300 - (int)(signal))' "$WORK/src/abi/signal.h" || fail "test setup: EXIT_SIGNALED not found"
expect fail "a one-argument macro changed" EXIT_SIGNALED

fresh
# struct file_info's own field: the first "int64_t  modified;" with its
# comment (found by text, not line number: additions above it move it).
line=$(grep -n '^    int64_t  modified;  *\/\* seconds since 1970' "$WORK/src/abi/file.h" | head -1 | cut -d: -f1)
[ -n "$line" ] || fail "test setup: file_info.modified not found"
sed -i "${line}s/^    int64_t  modified; /    uint64_t modified; /" "$WORK/src/abi/file.h"
sed -n "${line}p" "$WORK/src/abi/file.h" | grep -q 'uint64_t modified;' || fail "test setup: file_info.modified not found"
expect fail "a field's type changed (same size)" "type(struct file_info, modified)"

# An addition no lock holds: fine while it is made, refused for a release,
# and once frozen (freeze-additions) a change to it fails like any other.
fresh
printf '\n#define SOCKET_LATER_ADDITION 7u\n' >> "$WORK/src/abi/socket.h"
expect pass "an addition not yet frozen"
rc=0; out=$(cd "$WORK" && python3 tools/app_interface.py check --release 2>&1) || rc=$?
[ $rc -ne 0 ] || fail "an unfrozen addition passed a release check"
grep -qF SOCKET_LATER_ADDITION <<<"$out" || fail "the release check didn't name the addition ($out)"
# (today's minor number read from program.h: the next lock is one above)
minor=$(sed -n 's/^#define KOVALEN_NOTE_ABI_MINOR  \([0-9]*\)u.*/\1/p' "$WORK/src/abi/program.h")
[ -n "$minor" ] || fail "test setup: KOVALEN_NOTE_ABI_MINOR not found"
next=$((minor + 1))
(cd "$WORK" && python3 tools/app_interface.py freeze-additions >/dev/null)
ls "$WORK/src/abi/interface/" | grep -q "^v1\.$next\.lock\$" || fail "freeze-additions didn't write v1.$next.lock"
# K889: the new lock is v1.$next, so the kernel's minor number must follow.
rc=0; out=$(cd "$WORK" && python3 tools/app_interface.py check --release 2>&1) || rc=$?
[ $rc -ne 0 ] || fail "a new lock passed with KOVALEN_NOTE_ABI_MINOR left behind"
grep -qF KOVALEN_NOTE_ABI_MINOR <<<"$out" || fail "the check didn't name KOVALEN_NOTE_ABI_MINOR ($out)"
sed -i "s/^#define KOVALEN_NOTE_ABI_MINOR  ${minor}u/#define KOVALEN_NOTE_ABI_MINOR  ${next}u/" "$WORK/src/abi/program.h"
grep -q "KOVALEN_NOTE_ABI_MINOR  ${next}u" "$WORK/src/abi/program.h" || fail "test setup: KOVALEN_NOTE_ABI_MINOR not found"
# Audit 14 (r4 L10): the start files raised with it, or the check names them.
rc=0; out=$(cd "$WORK" && python3 tools/app_interface.py check --release 2>&1) || rc=$?
[ $rc -ne 0 ] || fail "start files left at the old minor passed"
grep -qF crt0.asm <<<"$out" || fail "the check didn't name crt0.asm ($out)"
set_start_minors "$next"
rc=0; (cd "$WORK" && python3 tools/app_interface.py check --release >/dev/null 2>&1) || rc=$?
[ $rc -eq 0 ] || fail "the release check failed after freezing"
sed -i 's/^#define SOCKET_LATER_ADDITION 7u/#define SOCKET_LATER_ADDITION 8u/' "$WORK/src/abi/socket.h"
expect fail "a frozen addition changed" SOCKET_LATER_ADDITION

# K889: the headers kovalen.h pulls in are locked too (v1.2.lock).
fresh
sed -i 's/^#define DISK_ALIGN /#define DISK_ALIGN 4096 \/\/ /' "$WORK/src/abi/disk.h"
grep -q '^#define DISK_ALIGN 4096' "$WORK/src/abi/disk.h" || fail "test setup: DISK_ALIGN not found"
expect fail "a number in a header kovalen.h pulls in changed" DISK_ALIGN
fresh
sed -i "s/^#define KOVALEN_NOTE_ABI_MINOR  ${minor}u/#define KOVALEN_NOTE_ABI_MINOR  $((minor - 1))u/" "$WORK/src/abi/program.h"
expect fail "the minor number below the newest lock" KOVALEN_NOTE_ABI_MINOR
fresh
sed -i "s/^\"\t\.long ${minor} \\\\n\"\( *\/\* KOVALEN_NOTE_ABI_MINOR\)/\"\t.long $((minor - 1)) \\\\n\"\1/" \
    "$WORK/user/musl/overlay/arch/x86_64/crt_arch.h"
grep -q "long $((minor - 1)) .*KOVALEN_NOTE_ABI_MINOR" "$WORK/user/musl/overlay/arch/x86_64/crt_arch.h" ||
    fail "test setup: crt_arch.h's minor note not found"
expect fail "the musl start file's minor note left behind" crt_arch.h
# hwinfo's answers grow by appending (abi/hwinfo.h): a size may grow; a
# field may not move.
fresh
python3 - "$WORK/src/abi/hwinfo.h" <<'PY'
import re, sys
p = sys.argv[1]; s = open(p).read()
old = "struct hwinfo_random {\n"
assert old in s, "test setup: struct hwinfo_random not found"
start = s.index(old); end = s.index("\n};", start)
s = s[:end] + "\n    uint64_t appended_later;" + s[end:]
s = re.sub(r"_Static_assert\(sizeof\(struct hwinfo_random\)[^;]*;", "", s)
open(p, "w").write(s)
PY
expect pass "a hwinfo answer grew at its end"
fresh
python3 - "$WORK/src/abi/hwinfo.h" <<'PY'
import re, sys
p = sys.argv[1]; s = open(p).read()
old = "struct hwinfo_random {\n    struct hwinfo_header h;\n"
assert old in s, "test setup: hwinfo_random's header not found"
s = s.replace(old, old + "    uint64_t inserted_early;\n", 1)
s = re.sub(r"_Static_assert\(sizeof\(struct hwinfo_random\)[^;]*;", "", s)
open(p, "w").write(s)
PY
expect fail "a field inserted in a hwinfo answer" hwinfo_random

find "$WORK" -mindepth 1 -delete
if [ $failures -eq 0 ]; then
    echo "app-interface-test: the frozen interface's check catches every break tried"
else
    echo "app-interface-test: $failures FAILED"
    exit 1
fi
