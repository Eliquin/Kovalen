#!/bin/bash
# run-bench.sh - boot the benchmark ISO in QEMU and keep its results.
#
#   tests/run-bench.sh ISO NAME
#
# BENCH_BOOTS=N (default 3) boots the ISO N times: build/bench/NAME/
# then holds boot-1.txt ... boot-N.txt. Separate boots, because the noise
# between boots (where memory lands, what the host does meanwhile) is
# larger than within one; tools/bench_compare.py takes the folder and
# combines the boots.
#
# The kernel runs the benchmarks chosen on its command line ("selftest
# kbench", src/test/kbench.h) and writes one KBENCH line per result to the
# serial port. This keeps those lines in build/bench/NAME/boot-N.txt, with a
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
OUT_DIR="build/bench/${NAME}"
LOG="build/test-serial.log"
BOOTS="${BENCH_BOOTS:-3}"
case "${BOOTS}" in
    ''|*[!0-9]*) echo "run-bench.sh: BENCH_BOOTS must be a number" >&2; exit 2 ;;
esac
[ "${BOOTS}" -ge 1 ] && [ "${BOOTS}" -le 20 ] || { echo "run-bench.sh: BENCH_BOOTS 1-20" >&2; exit 2; }
mkdir -p "${OUT_DIR}"
find "${OUT_DIR}" -maxdepth 1 -name 'boot-*.txt' -delete

export TEST_SMP="${BENCH_SMP:-4}"
export TEST_MEM="${BENCH_MEM:-1G}"
export TEST_TIMEOUT="${BENCH_TIMEOUT:-1800}"
export ONE_TEST=1                    # no whole-run host checks (network, disks)

accel="tcg"
[ -e /dev/kvm ] && [ -r /dev/kvm ] && accel="kvm"
host_cpu=$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null | sed 's/.*: //; s/ /_/g')
qemu_version=$(qemu-system-x86_64 --version | head -1 | sed 's/.*version \([^ ]*\).*/\1/')

for boot in $(seq 1 "${BOOTS}"); do
    OUT="${OUT_DIR}/boot-${boot}.txt"
    echo "==> benchmark boot ${boot} of ${BOOTS}"
    tests/run-tests.sh "${ISO}"
    STATUS=$?
    {
        echo "# Kovalen kernel benchmarks (tests/run-bench.sh); compare with tools/bench_compare.py"
        echo "HOST-HEADER machine=qemu qemu=${qemu_version} accel=${accel} host_cpu=${host_cpu:-unknown} smp=${TEST_SMP} mem=${TEST_MEM} boot=${boot} date=$(date -u +%Y-%m-%dT%H:%MZ)"
        grep -a '^KBENCH' "${LOG}" | tr -d '\r'
    } > "${OUT}.new"
    mv -f "${OUT}.new" "${OUT}"
    if grep -q '^KBENCH-FAIL' "${OUT}"; then
        grep '^KBENCH-FAIL' "${OUT}" >&2
        echo "==> SOME BENCHMARKS FAILED (${OUT})" >&2
        exit 1
    fi
    if [ "${STATUS}" != 0 ] || ! grep -q '^KBENCH-END .*ALL BENCHMARKS RAN' "${OUT}"; then
        echo "==> THE BENCHMARK RUN DID NOT FINISH (see ${LOG})" >&2
        exit 1
    fi
done
echo "==> $(grep -c '^KBENCH ' "${OUT_DIR}/boot-1.txt") results x ${BOOTS} boots in ${OUT_DIR}/"
