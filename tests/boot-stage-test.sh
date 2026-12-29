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
#   stall-network        contained (its work in a worker): the boot stops
#                        waiting at the deadline, the stage is recorded as
#                        "did not finish", the boot goes on, login screen
#   stall-storage        contained, the storage stage stalled: it fails
#                        late, and the network stage after it does NOT
#                        stall too (the outside audit of src/boot)
#   stall-ahci           one contained WORKER stalled (bootstage.stall=ahci,
#                        an AHCI controller and an NVMe disk attached): the
#                        boot stops waiting for it at its deadline, the NVMe
#                        disk starts beside it all the same, and the worker
#                        is recorded as finished late when it ends
#   stall-net0           the same for network adapters: two e1000 cards, the
#                        first one's worker stalled; the second registers
#                        during the stage, the first late - and each keeps
#                        the name of its PCI place (K447): the second is
#                        eth1, the first eth0, late or not
#   stall-devices        not contained: the watchdog reports it while it
#                        runs, the stage is logged as late, login screen
#   hang-security        stalled past deadline + grace with
#                        bootstage.hang=act (a release's behaviour): acted
#                        on - the rescue console, no services
#   hang-devices         the same before the file system is up: the stop
#                        screen, naming the stage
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
"stall-network    |dev    |boot:Boot stage: network had a problem - did not finish within its deadline of 10000 ms|Boot stage: its worker stalls"
"stall-ahci       |dev    |boot:Boot stage: storage: worker 'ahci' finished late|Boot stage: storage had a problem - did not finish within its deadline of 30000 ms (ahci) && SSD at && its worker 'ahci' did not finish within its deadline of 30000 ms"
"stall-net0       |dev    |boot:Boot stage: network: worker 'net0|Boot stage: network had a problem - did not finish within its deadline of 10000 ms (net0 && eth1, MAC 52:54:00:12:34:57 && eth0, MAC 52:54:00:12:34:56"
"stall-storage    |dev    |boot:Boot stage: storage had a problem - did not finish within its deadline of 30000 ms|NOT Boot stage: network had a problem && NOT (bootstage.stall): network"
"stall-devices    |dev    |boot:Watchdog: boot stage 'devices' late|over its deadline of 10000 ms"
"hang-security    |dev    |rescue:boot stage 'security' did not finish in|The rescue console opens; no services start"
"hang-devices     |dev    |crash:boot stage 'devices' did not finish in"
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
    stall-ahci)       option "$s" bootstage.stall=ahci ;;
    stall-net0)       option "$s" bootstage.stall=net0 ;;
    stall-storage)    option "$s" bootstage.stall=storage ;;
    stall-devices)    option "$s" bootstage.stall=devices ;;
    hang-security)    option "$s" "bootstage.stall=security bootstage.hang=act" ;;
    hang-devices)     option "$s" "bootstage.stall=devices bootstage.hang=act" ;;
    stall-memory)     option "$s" bootstage.stall=memory ;;
    release-ignores)  option "$s" bootstage.fail=filesystems ;;
    *) echo "unknown case $name" >&2; return 1 ;;
    esac
}

# The devices a case needs (stick-lib.sh: machine). The NVMe disk is an
# empty image, attached read-only: only its start is looked at.
machine() {
    case "$1" in
    stall-ahci)
        [ -f "$W/nvme.img" ] || truncate -s 16M "$W/nvme.img"
        printf '%s\n' -device ahci,id=ahci \
            -drive "file=$W/nvme.img,if=none,id=nv,format=raw,readonly=on" \
            -device nvme,drive=nv,serial=STAGETEST ;;
    stall-net0)
        printf '%s\n' -nic user,model=e1000,mac=52:54:00:12:34:56 \
            -nic user,model=e1000,mac=52:54:00:12:34:57 ;;
    esac
}

run_all
