#!/usr/bin/env bash
# =============================================================================
# boot-stage-test.sh - the kernel's boot stages (src/boot/boot_stage.h), end
# to end: a stage made to fail or to stall with the boot options
# bootstage.fail=<stage> and bootstage.stall=<stage>, and each answer
# checked against the stage's class.
#
#   tests/boot-stage-test.sh     (make test-boot-stages; after `make
#                                 release` and `make kovalen.iso`)
#
#   stages-clean         nothing changed: every stage logged, login screen
#   fail-network         optional: logged, the boot goes on, login screen
#   fail-filesystems     recoverable: the rescue console, no services
#   fail-bootfiles       recoverable, before the timer runs: the same
#   fail-memory          fatal: a kernel crash report naming the stage
#   stall-network        past its deadline: the watchdog reports it while
#                        it runs, the stage is logged as late, login screen
#   stall-memory         too early to stall (no scheduler): said so, boots
#   release-ignores      a release stick ignores bootstage.*: login screen
#
# The sticks are changed, booted and judged by tests/stick-lib.sh.
# Options: JOBS=n, TIMEOUT=s (as there). Exit status 0 only if every case
# passed.
# =============================================================================
set -u
W=build/boot-stage-test
QEMU_SMP=2                      # the processors stage starts one more
. tests/stick-lib.sh
stick_lib_check

# name | stick | expect | one more line the log must hold
CASES=(
"stages-clean     |dev    |boot:Boot stage: security - |Boot stage: file systems -  && in /res/services, 0 problem(s) && initk: accountk: starting -> ready && initk: netk: starting -> ready && accountk: attached: passwords are checked here"
"fail-network     |dev    |boot:Boot stage: network had a problem - it was made to fail (bootstage.fail). The boot goes on (an optional stage)"
"fail-filesystems |dev    |rescue:boot stage 'file systems' failed: it was made to fail|Init: not started - a boot stage failed"
"fail-bootfiles   |dev    |rescue:boot stage 'boot files' failed: it was made to fail|Init: not started - a boot stage failed"
"fail-memory      |dev    |crash:boot stage 'memory' failed: it was made to fail"
"stall-network    |dev    |boot:Watchdog: boot stage 'network' late|over its deadline of 10000 ms"
"stall-memory     |dev    |boot:Boot stage: memory can't stall"
"release-ignores  |release|boot:'bootstage.fail' and 'bootstage.stall' ignored - a release build does not test its boot"
)

prepare() {
    local name="$1" s="$2"
    case "$name" in
    stages-clean)     ;;
    fail-network)     option "$s" bootstage.fail=network ;;
    fail-filesystems) option "$s" bootstage.fail=filesystems ;;
    fail-bootfiles)   option "$s" bootstage.fail=bootfiles ;;
    fail-memory)      option "$s" bootstage.fail=memory ;;
    stall-network)    option "$s" bootstage.stall=network ;;
    stall-memory)     option "$s" bootstage.stall=memory ;;
    release-ignores)  option "$s" bootstage.fail=filesystems ;;
    *) echo "unknown case $name" >&2; return 1 ;;
    esac
}

run_all
