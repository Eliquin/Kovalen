#!/usr/bin/env bash
# =============================================================================
# syscall-contract-test.sh - the system call contract's check
# (tools/syscall_contract.py, K1713) tried on copies of the tree broken on
# purpose.
#
#   tests/host/syscall-contract-test.sh <work folder>       (make host-tests)
#
# The untouched copy passes; each kind of drift between a call's
# documentation and its kernel handler fails and names the call: K1710's
# four-argument SYS_SECURITY (in abi/syscall.h, and in security.h's
# signature line), an operation's signature line with more arguments than
# the handler reads, a handler that starts reading a register its
# documentation doesn't list, an optional argument dropped from the text,
# "..." instead of a count, a comment without an argument list, a call
# without a handler. Without this, a check that silently passed everything
# would look exactly like a check that found nothing.
# =============================================================================
set -euo pipefail
WORK="${1:?usage: syscall-contract-test.sh WORK_FOLDER}"
failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }

fresh() {
    mkdir -p "$WORK"
    find "$WORK" -mindepth 1 -delete
    mkdir -p "$WORK/tools"
    cp tools/syscall_contract.py "$WORK/tools/"
    cp -r src "$WORK/"
}

# change FILE SED-EXPRESSION TEXT-THAT-MUST-THEN-BE-THERE
change() {
    sed -i "$2" "$WORK/$1"
    grep -qF -- "$3" "$WORK/$1" || fail "test setup: the change to $1 did not apply ($2)"
}

# expect pass|fail WHAT [TEXT THE OUTPUT MUST NAME]
expect() {
    local want="$1" what="$2" name="${3:-}" out rc=0
    out=$(cd "$WORK" && python3 tools/syscall_contract.py check 2>&1) || rc=$?
    if [ "$want" = pass ] && [ $rc -ne 0 ]; then
        fail "$what: refused ($out)"
    elif [ "$want" = fail ] && [ $rc -eq 0 ]; then
        fail "$what: passed, but the documentation and the kernel disagree"
    elif [ -n "$name" ] && ! grep -qF -- "$name" <<<"$out"; then
        fail "$what: refused without naming $name ($out)"
    fi
}

fresh
expect pass "the tree as it is"

# K1710 itself: SYS_SECURITY documented with four arguments.
fresh
change src/abi/syscall.h 's/(uint32_t op = SECURITY_\* or AGENT_\*, a, b, c, d)/(uint32_t op = SECURITY_* or AGENT_*, a, b, c)/' \
    '(uint32_t op = SECURITY_* or AGENT_*, a, b, c)'
expect fail "K1710: syscall.h's four-argument SYS_SECURITY" "SYS_SECURITY documented with 4"

fresh
change src/abi/security.h 's/SYS_SECURITY(uint32_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)/SYS_SECURITY(uint32_t op, uint64_t a, uint64_t b, uint64_t c)/' \
    'SYS_SECURITY(uint32_t op, uint64_t a, uint64_t b, uint64_t c)'
expect fail "K1710: security.h's four-argument signature" "abi/security.h:7: SYS_SECURITY"

# An operation's line may use fewer registers, never more than the handler.
fresh
change src/abi/net.h 's/SYS_NET(NET_STATUS, struct net_status \*out)/SYS_NET(NET_STATUS, struct net_status *out, a, b, c, d, e)/' \
    'SYS_NET(NET_STATUS, struct net_status *out, a, b, c, d, e)'
expect fail "an operation given more arguments than the handler reads" "an operation of SYS_NET"

# The kernel side drifts: a handler reads a register its text doesn't list.
fresh
change src/proc/syscall_camera.c 's/        return info_call(a);/        return info_call(a + d);/' \
    'return info_call(a + d);'
expect fail "a handler reading one register more" "SYS_CAMERA documented with 4"

# ... or stops reading one (the text still lists it).
fresh
change src/proc/syscall.c 's/if (map_flags \& ~/if (0 \& ~/; s/= (map_flags \& MAP_WRITE)/= (0 \& MAP_WRITE)/' \
    '= (0 & MAP_WRITE)'
expect fail "a handler reading one register fewer" "SYS_SHM_MAP documented with 2"

# Optional arguments count: dropping "[, flags]" from the text is drift.
fresh
change src/abi/syscall.h 's/size_t length\[, CONSOLE_WRITE_SCREEN_ONLY\])/size_t length)/' \
    '(const char *text, size_t length)'
expect fail "an optional argument dropped from the text" "SYS_CONSOLE_WRITE documented with 2"

# "..." is not a count.
fresh
change src/abi/syscall.h 's/(uint32_t op = NET_\*, a, b, c, d)/(uint32_t op = NET_*, ...)/' \
    '(uint32_t op = NET_*, ...)'
expect fail "\"...\" instead of a count" "SYS_NET's argument list says"

# Every call has its argument list.
fresh
change src/abi/syscall.h 's|^\(    SYS_GETPID        = 6,  /\* \)()  *|\1|' 'SYS_GETPID        = 6,  /* ->'
expect fail "a comment without an argument list" "SYS_GETPID's comment does not start"

# Every call has a handler.
fresh
change src/proc/syscall.c 's/^    \[SYS_YIELD\]         = sys_yield,$/    \/* yield gone *\//' '/* yield gone */'
expect fail "a call without a handler" "SYS_YIELD (10) has no handler"

find "$WORK" -mindepth 1 -delete
if [ "$failures" -eq 0 ]; then
    echo "syscall-contract-test: the system call contract's check catches every drift tried"
else
    echo "syscall-contract-test: $failures FAILED"
    exit 1
fi
