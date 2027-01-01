#!/bin/sh
# check_release_kernel.sh KERNEL.ELF - a release kernel holds no test code
# (audit 13, security finding 11; GNUmakefile, RELEASE_OBJECTS).
#
# Checked on the linked kernel, not assumed from the object list:
#   - the lists of kernel tests and benchmarks (linker.ld's .kernel_tests
#     and .kernel_benches) are empty;
#   - no symbol of the test harness (src/test: the runner's options, the
#     power-cut disk, the test volumes, the test app installer, the
#     benchmark timers) is in it;
#   - the kernel shell's `crash` command (a panic on purpose) is not;
#   - nor the test doors of the root prompt, the root dialog's checks and
#     the secure screen (K1400 review F9: they forge a request's state, a
#     grant, a lock, a program posing as the secure screen).
#   - nor ps2_inject and the PS/2 test doors (K1400 review 2 N7: a key,
#     Ctrl+Alt+Del included, that no person pressed).
#   - nor the user-space fault switch (K1448: system calls failed on cue).
# Exit 0 when it holds none of these, 1 (with what was found) otherwise.
set -u
elf=$1
syms=$(nm "$elf") || { echo "check_release_kernel: can't read $elf" >&2; exit 1; }
fail=0
addr() { printf '%s\n' "$syms" | awk -v n="$1" '$3 == n { print $1 }'; }
for list in kernel_tests kernel_benches; do
    start=$(addr "__${list}_start")
    end=$(addr "__${list}_end")
    if [ -z "$start" ] || [ "$start" != "$end" ]; then
        echo "error: $elf is a release kernel with a non-empty .$list list" >&2
        fail=1
    fi
done
found=$(printf '%s\n' "$syms" | awk '{ print $3 }' |
        grep -E '^(powercut_|ktest_volume_|ktest_app_|ktest_option|ktest_name_matches|ktest_run_inner|ktest_at_end|kbench_time|kbench_record|kbench_parallel|cmd_crash$|rootprompt_test_|rootrun_test_|session_secure_test_|ps2_inject$|ps2_test_|syscall_test_fault_|test_fault_take$)' || true)
if [ -n "$found" ]; then
    echo "error: $elf is a release kernel that holds test code:" >&2
    printf '    %s\n' $found >&2
    fail=1
fi
exit $fail
