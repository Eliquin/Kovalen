#!/usr/bin/env bash
# =============================================================================
# ktest-harness-test.sh - the kernel test runner's own checks that need a
# run of their own (src/test/ktest.c; audit 13). Each case is a
# `make test-one` that MUST fail, for the reason it names:
#
#   no-match     KTEST= that matches no test: refused ("no test matches"),
#                never "0 of 0 tests passed. ALL TESTS PASSED" (a mistyped
#                rerun used to go green)
#   bad-number   ktest.mem=2 (a switch takes 0 or 1): refused, not quietly
#                ignored (a ktest.repeat= soak that isn't a number no longer
#                runs once either; KTEST_CMDLINE can't give one: test-one
#                sets its own)
#   hung         a test that never ends (ktest_selfcheck_..., picked only
#                with ktest.selfcheck=1) with ktest.timeout=5: the
#                watchdog names it, shows where the runner waits and its
#                stack, and ends the run as failed - long before the
#                host's time limit
#
#   tests/ktest-harness-test.sh     (make test-harness; run it under
#                                    flock /tmp/kovalen-qemu.lock as every
#                                    QEMU run - `make test` already is)
#
# The logs stay in build/ktest-harness-CASE.log. Exit status 0 only if
# every case failed as it must.
# =============================================================================
set -u
MAKE_CMD="${MAKE:-make}"
failed=0

# name | KTEST | KTEST_CMDLINE | longest it may take (s) | lines the log must hold (&&)
CASES=(
"no-match   |ktest_no_such_test_zz9  |                                  |240 |ktest: no test matches the choice"
"bad-number |ktest_number_options    |ktest.mem=2                       |240 |the boot option ktest.mem= is not such a number"
"hung       |ktest_selfcheck_a_hung  |ktest.selfcheck=1 ktest.timeout=5 |300 |ktest: HUNG - the test ktest_selfcheck_a_hung_test_is_reported && waiting on 'ktest selfcheck: never woken' && Stack trace && Blocked threads && the run ends here"
)

trim() { local s="$1"; s="${s#"${s%%[![:space:]]*}"}"; printf '%s' "${s%"${s##*[![:space:]]}"}"; }

for entry in "${CASES[@]}"; do
    IFS='|' read -r name ktest cmdline limit expect <<< "${entry}"
    name="$(trim "${name}")"; ktest="$(trim "${ktest}")"; cmdline="$(trim "${cmdline}")"
    limit="$(trim "${limit}")"; expect="$(trim "${expect}")"
    log="build/ktest-harness-${name}.log"
    start=$(date +%s)
    # TEST_TIMEOUT: the host's guard, well above the case's limit - a
    # case that only the guard ends (status 124) has failed its check.
    "${MAKE_CMD}" --no-print-directory test-one KTEST="${ktest}" KTEST_CMDLINE="${cmdline}" \
        TEST_TIMEOUT=$(( limit + 120 )) > "build/ktest-harness-${name}.make.log" 2>&1
    status=$?
    took=$(( $(date +%s) - start ))
    cp build/test-serial.log "${log}" 2>/dev/null || : > "${log}"
    why=""
    if [ "${status}" = 0 ]; then
        why="the run PASSED (exit 0) - it must fail"
    elif grep -q "TIMEOUT: the kernel did not finish" "build/ktest-harness-${name}.make.log"; then
        why="only the host's time limit ended it"
    elif [ "${took}" -gt "${limit}" ]; then
        why="it took ${took} s (at most ${limit})"
    else
        rest="${expect}"
        while [ -n "${rest}" ]; do
            line="$(trim "${rest%%&&*}")"
            if [ "${rest}" = "${rest#*&&}" ]; then rest=""; else rest="${rest#*&&}"; fi
            grep -aqF -- "${line}" "${log}" || { why="the log lacks: ${line}"; break; }
        done
    fi
    if [ -z "${why}" ]; then
        echo "==> harness check ${name}: failed as it must (${took} s)"
    else
        echo "==> HARNESS CHECK ${name} FAILED: ${why} (see ${log})" >&2
        failed=1
    fi
done
[ "${failed}" = 0 ] && echo "==> host check: the test runner refuses empty and bad choices and names a hung test"
exit "${failed}"
