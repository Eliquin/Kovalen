#!/bin/bash
# run-bench.sh - boot the benchmark ISO in QEMU and keep its results.
#
#   tests/run-bench.sh ISO NAME
#
# The kernel runs the benchmarks chosen on its command line ("selftest
# kbench", src/test/kbench.h) and writes one KBENCH line per result to the
# serial port. This keeps those lines in build/bench/NAME.txt, with a
# header saying on what they were measured: the kernel's own header line
# (commit, CPUs, RAM, clock) and the host's (QEMU, acceleration, the
# host's processor). tools/bench_compare.py compares two such files.
#
# The machine is fixed so that runs are comparable: 4 processors and
# 1 GiB unless BENCH_SMP / BENCH_MEM say otherwise (the header records
# them). The boot itself is tests/run-tests.sh's, unchanged.
set -u

ISO="${1:?usage: run-bench.sh ISO NAME}"
NAME="${2:?usage: run-bench.sh ISO NAME}"
case "${NAME}" in
    */*|.*|"") echo "run-bench.sh: NAME must be a plain file name" >&2; exit 2 ;;
esac
OUT_DIR="build/bench"
OUT="${OUT_DIR}/${NAME}.txt"
LOG="build/test-serial.log"
mkdir -p "${OUT_DIR}"

export TEST_SMP="${BENCH_SMP:-4}"
export TEST_MEM="${BENCH_MEM:-1G}"
export TEST_TIMEOUT="${BENCH_TIMEOUT:-1800}"
export ONE_TEST=1                    # no whole-run host checks (network, disks)

tests/run-tests.sh "${ISO}"
STATUS=$?

accel="tcg"
[ -e /dev/kvm ] && [ -r /dev/kvm ] && accel="kvm"
host_cpu=$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null | sed 's/.*: //; s/ /_/g')
qemu_version=$(qemu-system-x86_64 --version | head -1 | sed 's/.*version \([^ ]*\).*/\1/')

{
    echo "# Kovalen kernel benchmarks (tests/run-bench.sh); compare with tools/bench_compare.py"
    echo "HOST-HEADER machine=qemu qemu=${qemu_version} accel=${accel} host_cpu=${host_cpu:-unknown} smp=${TEST_SMP} mem=${TEST_MEM} date=$(date -u +%Y-%m-%dT%H:%MZ)"
    grep -a '^KBENCH' "${LOG}" | tr -d '\r'
} > "${OUT}.new"
mv -f "${OUT}.new" "${OUT}"

results=$(grep -c '^KBENCH ' "${OUT}")
if grep -q '^KBENCH-FAIL' "${OUT}"; then
    grep '^KBENCH-FAIL' "${OUT}" >&2
    echo "==> SOME BENCHMARKS FAILED (${OUT})" >&2
    exit 1
fi
if [ "${STATUS}" != 0 ] || ! grep -q '^KBENCH-END .*ALL BENCHMARKS RAN' "${OUT}"; then
    echo "==> THE BENCHMARK RUN DID NOT FINISH (see ${LOG})" >&2
    exit 1
fi
echo "==> ${results} results in ${OUT}"
