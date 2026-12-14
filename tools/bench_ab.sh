#!/bin/bash
# bench_ab.sh - measure two kernels with their boots alternated.
#
#   tools/bench_ab.sh A.iso B.iso NAME_A NAME_B [BOOTS]
#
# Boots A, B, A, B, ... BOOTS times each (default 5) through
# tests/run-bench.sh, and gathers build/bench/NAME_A/boot-N.txt and
# build/bench/NAME_B/boot-N.txt. Alternating matters: a shared host speeds
# up and slows down over minutes, and boots of one side run all before
# the other's would take that drift for a change in the code (measured,
# December 2026: up to 18 % between back-to-back sets of the same kernel).
# Then: tools/bench_compare.py build/bench/NAME_A build/bench/NAME_B
#
# The ISOs are copied first, so `make` may rebuild meanwhile. Each must be
# a benchmark ISO (make build/kovalen-bench.iso KBENCH=...).
set -u
A_ISO="${1:?usage: bench_ab.sh A.iso B.iso NAME_A NAME_B [BOOTS]}"
B_ISO="${2:?usage: bench_ab.sh A.iso B.iso NAME_A NAME_B [BOOTS]}"
A_NAME="${3:?usage: bench_ab.sh A.iso B.iso NAME_A NAME_B [BOOTS]}"
B_NAME="${4:?usage: bench_ab.sh A.iso B.iso NAME_A NAME_B [BOOTS]}"
BOOTS="${5:-5}"
case "${BOOTS}" in ''|*[!0-9]*) echo "bench_ab.sh: BOOTS must be a number" >&2; exit 2 ;; esac
for n in "${A_NAME}" "${B_NAME}"; do
    case "${n}" in */*|.*|""|*.tmp) echo "bench_ab.sh: bad name '${n}'" >&2; exit 2 ;; esac
done
[ "${A_NAME}" != "${B_NAME}" ] || { echo "bench_ab.sh: the names must differ" >&2; exit 2; }

work=$(mktemp -d)
trap 'find "${work}" -delete 2>/dev/null' EXIT
cp "${A_ISO}" "${work}/a.iso" && cp "${B_ISO}" "${work}/b.iso" || exit 1
for n in "${A_NAME}" "${B_NAME}"; do
    mkdir -p "build/bench/${n}"
    find "build/bench/${n}" -maxdepth 1 -name 'boot-*.txt' -delete
done

for boot in $(seq 1 "${BOOTS}"); do
    for side in a b; do
        if [ "${side}" = a ]; then name="${A_NAME}"; else name="${B_NAME}"; fi
        echo "==> boot ${boot} of ${BOOTS}: ${name}"
        BENCH_BOOTS=1 flock /tmp/kovalen-qemu.lock \
            tests/run-bench.sh "${work}/${side}.iso" "${name}.tmp" > "${work}/run.log" 2>&1
        status=$?
        if [ "${status}" != 0 ]; then
            tail -20 "${work}/run.log" >&2
            echo "==> bench_ab.sh: boot ${boot} of ${name} failed" >&2
            exit 1
        fi
        mv "build/bench/${name}.tmp/boot-1.txt" "build/bench/${name}/boot-${boot}.txt"
        rmdir "build/bench/${name}.tmp"
    done
done
echo "==> ${BOOTS} boots each, alternated: build/bench/${A_NAME} build/bench/${B_NAME}"
