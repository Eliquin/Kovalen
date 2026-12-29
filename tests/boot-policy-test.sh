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
#   release-font       the font file changed             met without it, login screen
#                                                        with the built-in fonts
#   release-kernel     /boot/kernel.elf changed          rescue console
#   release-critical   /boot/bin/desktop changed         rescue console
#   release-service    a service file changed            rescue console
#   release-missing    the desktop not loaded            rescue console
#   release-no-list    the list of hashes not loaded     rescue console, locked
#                                                        (every file left out,
#                                                        accountk with them)
#   release-rewritten  desktop changed AND its line in
#                      the list rewritten to match       rescue console, locked
#                                                        (the list is not the
#                                                        kernel's own)
#   release-alias      the desktop loaded once more as
#                      /boot/desktop (found as /bin too) rescue console
#   release-selftest   the boot menu says selftest       ignored, login screen
#   release-crashtest  selftest with make test's crash
#                      checks (early_fault_test,
#                      nested_crash_test)                ignored, login screen
#   release-damaged    a line of the list damaged        rescue console, locked
#   release-loosen     desktop changed, and the boot
#                      menu says bootpolicy=development  rescue console (ignored)
#   release-no-session sessionk.conf not loaded          rescue console
#   dev-no-session     development stick, sessionk.conf
#                      not loaded                        initk opens the
#                                                        rescue console
#   dev-session-off    development stick, the boot menu
#                      says service.sessionk=off         initk opens the
#                                                        rescue console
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
# The sticks are changed, booted and judged by tests/stick-lib.sh.
# Options: JOBS=n (machines at once, default CPU count, max 4),
#          TIMEOUT=s (seconds per machine, default 150).
# Exit status 0 only if every case passed.
# =============================================================================
set -u
W=build/boot-policy-test
. tests/stick-lib.sh
stick_lib_check

NOT_STARTED="Init: not started - the release boot policy was not met"
# name | stick | expect | one more line the log must hold
CASES=(
"release-clean    |release|boot:Boot policy: release - met: every boot file matched"
"release-optional |release|boot:Boot policy: release - met without 1 optional file"
"release-font     |release|boot:Boot policy: release - met without 1 optional file|fonts: /res/fonts/fonts.kfp: can't open it"
"release-kernel   |release|rescue:release boot policy: the kernel (/boot/kernel.elf) does not match its hash|$NOT_STARTED"
"release-critical |release|rescue:release boot policy: the critical file /boot/bin/desktop does not match its hash|$NOT_STARTED"
"release-service  |release|rescue:release boot policy: the critical file /boot/res/services/sessionk.conf does not match|$NOT_STARTED"
"release-missing  |release|rescue:release boot policy: the critical file /boot/bin/desktop is missing|$NOT_STARTED"
"release-no-list  |release|locked:release boot policy: there is no list of hashes on the boot stick|left out - none could be checked && $NOT_STARTED"
"release-damaged  |release|locked:release boot policy: the list of hashes is damaged (line 3|$NOT_STARTED"
"release-rewritten|release|locked:release boot policy: the list of hashes on the boot stick is not the one this kernel was built with|$NOT_STARTED"
"release-alias    |release|rescue:release boot policy: the critical file /boot/desktop is not in the list of hashes|$NOT_STARTED"
"release-selftest |release|boot:Tests: 'selftest' ignored - a release build does not run the kernel tests"
"release-crashtest|release|boot:Tests: 'early_fault_test' ignored - a release build does not crash on purpose|Tests: 'nested_crash_test' ignored"
"release-loosen   |release|rescue:release boot policy: the critical file /boot/bin/desktop does not match its hash|'bootpolicy=development' ignored && $NOT_STARTED"
"release-no-session|release|rescue:release boot policy: the critical file /boot/res/services/sessionk.conf is missing|$NOT_STARTED"
"dev-no-session   |dev    |initrescue:there is no session service: no service file says role = \"session\""
"dev-session-off  |dev    |initrescue:the session service sessionk is off for this boot (service.sessionk=off)"
"dev-critical     |dev    |boot:a release build would have stopped at the rescue console here: the critical file /boot/bin/desktop"
"dev-tightened    |dev    |rescue:release boot policy: the critical file /boot/bin/desktop does not match its hash|$NOT_STARTED"
)

prepare() {
    local name="$1" s="$2"
    case "$name" in
    release-clean)    ;;
    release-optional) change "$s" /boot/bin/hello ;;
    release-font)     change "$s" /boot/res/fonts/fonts.kfp ;;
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
    release-crashtest) option "$s" "selftest early_fault_test nested_crash_test" ;;
    release-loosen)   change "$s" /boot/bin/desktop && option "$s" bootpolicy=development ;;
    release-no-session) unload "$s" /boot/res/services/sessionk.conf ;;
    dev-no-session)   unload "$s" /boot/res/services/sessionk.conf ;;
    dev-session-off)  option "$s" service.sessionk=off ;;
    dev-critical)     change "$s" /boot/bin/desktop ;;
    dev-tightened)    change "$s" /boot/bin/desktop && option "$s" bootpolicy=release ;;
    *) echo "unknown case $name" >&2; return 1 ;;
    esac
}

run_all
