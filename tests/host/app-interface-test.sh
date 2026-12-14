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
    mkdir -p "$WORK/tools" "$WORK/src" "$WORK/user/wm"
    cp tools/app_interface.py "$WORK/tools/"
    cp -r src/abi "$WORK/src/"
    cp user/wm/protocol.h "$WORK/user/wm/"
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

find "$WORK" -mindepth 1 -delete
if [ $failures -eq 0 ]; then
    echo "app-interface-test: the frozen interface's check catches every break tried"
else
    echo "app-interface-test: $failures FAILED"
    exit 1
fi
