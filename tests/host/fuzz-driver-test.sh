#!/usr/bin/env bash
# fuzz-driver-test.sh - the fuzz drivers' own check (K37): a crash that
# needs the inputs before it, and the two ways to replay one.
#
#   tests/host/fuzz-driver-test.sh OUT_DIR
#
# Builds tools/fuzz/driver.c and tools/fuzz/net/driver.c around a target
# that keeps state between inputs (tests/host/fuzz_driver_target.c), with
# the sanitizers and coverage as the fuzzers have them, then checks, for
# each driver:
#   1. without -fork a stateful crash is found, its saved file alone runs
#      cleanly, and the replay line the driver prints (seed and run number)
#      brings the crash back - also one 40 inputs deep in the mutated ones,
#      where the run number must be exact (one fewer: no crash);
#   2. with -fork the same inputs run cleanly (nothing carries over), and
#      the children's coverage reaches the parent;
#   3. with -fork a crash that needs no earlier input ends the run, and its
#      saved file crashes alone.
set -uo pipefail

out="${1:?usage: fuzz-driver-test.sh OUT_DIR}"
here="$(cd "$(dirname "$0")/../.." && pwd)"
mkdir -p "$out"
work="$(mktemp -d "$out/run.XXXXXX")"
fail=0
check() {                       # check CONDITION-RESULT "what"
    if [ "$1" -eq 0 ]; then echo "  ok: $2"; else echo "  FAILED: $2"; fail=1; fi
}

san=(-g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -Wall -Wextra -Werror)
gcc "${san[@]}" -c "$here/tools/fuzz/driver.c" -o "$work/driver.o" || exit 1
gcc "${san[@]}" -c "$here/tools/fuzz/net/driver.c" -o "$work/netdriver.o" || exit 1
gcc "${san[@]}" -fsanitize-coverage=trace-pc -c "$here/tests/host/fuzz_driver_target.c" \
    -o "$work/target.o" || exit 1
gcc "${san[@]}" "$work/target.o" "$work/driver.o" -o "$work/fz" || exit 1
gcc "${san[@]}" "$work/target.o" "$work/netdriver.o" -o "$work/nf" || exit 1

mkdir -p "$work/seeds" "$work/solo" "$work/deep"
printf 'ARM!' > "$work/deep/1-arm"
printf 'ARM!' > "$work/seeds/1-arm"
printf 'BOOM' > "$work/seeds/2-boom"
cp "$work/seeds/"* "$work/solo/"
printf 'SOLO' > "$work/solo/3-solo"
export ASAN_OPTIONS="abort_on_error=1:detect_leaks=1:symbolize=0"

echo "fuzz driver (tools/fuzz/driver.c):"
mkdir -p "$work/c1" "$work/c2" "$work/c3" "$work/c4" "$work/c5"
"$work/fz" -quiet -corpus "$work/deep" -seed 9 -runs 100 -crashes "$work/c4" \
    > /dev/null 2> "$work/4.err"
check $(( $? == 0 )) "a crash 40 inputs after the one that set it up is found"
grep -q -- "-seed 9 -runs 40 " "$work/4.err"
check $? "the replay line names that run (-seed 9 -runs 40)"
"$work/fz" -quiet -corpus "$work/deep" -seed 9 -runs 40 -crashes "$work/c5" > /dev/null 2>&1
check $(( $? == 0 )) "... which brings the crash back"
"$work/fz" -quiet -corpus "$work/deep" -seed 9 -runs 39 > /dev/null 2>&1
check $? "... and one run fewer does not crash"
"$work/fz" -quiet -corpus "$work/seeds" -seed 5 -runs 10 -crashes "$work/c1" \
    > "$work/1.out" 2> "$work/1.err"
check $(( $? == 0 )) "a crash that needs an earlier input is found"
saved=$(ls "$work/c1" | head -n 1)
[ -n "$saved" ] && [ "$(cat "$work/c1/$saved")" = "BOOM" ]
check $? "the input saved is the one that crashed (BOOM)"
"$work/fz" "$work/c1/$saved" > "$work/1r.out" 2>&1
check $? "... and it runs cleanly alone (the state was the earlier input's)"
grep -q -- "-seed 5 -runs 1 " "$work/1.err"
check $? "the crash message gives the replay line (-seed 5 -runs 1)"
"$work/fz" -quiet -corpus "$work/seeds" -seed 5 -runs 1 -crashes "$work/c2" \
    > /dev/null 2>&1
check $(( $? == 0 )) "the replay line brings the crash back"
"$work/fz" -fork -quiet -corpus "$work/seeds" -seed 5 -runs 300 > "$work/2.out" 2>&1
check $? "with -fork the same inputs run cleanly (nothing carries over)"
edges=$(sed -n 's/.* \([0-9][0-9]*\) edges reached.*/\1/p' "$work/2.out" | tail -n 1)
[ -n "$edges" ] && [ "$edges" -ge 5 ]   # start-up alone: 1
check $? "with -fork the children's coverage reaches the parent (${edges:-no} edges)"
"$work/fz" -fork -quiet -corpus "$work/solo" -seed 5 -runs 300 -crashes "$work/c3" \
    > "$work/3.out" 2> "$work/3.err"
code=$?
check $(( code != 1 )) "with -fork a crash ends the run with exit 1 (got $code)"
grep -q "crashed in a process of its own" "$work/3.err"
check $? "... saying it crashed in a process of its own"
saved=$(ls "$work/c3" | head -n 1)
[ -n "$saved" ] && [ "$(cat "$work/c3/$saved")" = "SOLO" ]
check $? "... the input saved is SOLO"
"$work/fz" "$work/c3/$saved" > /dev/null 2>&1
check $(( $? == 0 )) "... and it crashes alone"

echo "network fuzz driver (tools/fuzz/net/driver.c):"
"$work/nf" -seed=9 -runs=100 -crash="$work/n4.bin" "$work/deep/1-arm" > /dev/null 2> "$work/n4.err"
check $(( $? == 0 )) "a crash 40 inputs after the one that set it up is found"
grep -q -- "-seed=9 -runs=40 " "$work/n4.err"
check $? "the replay line names that run (-seed=9 -runs=40)"
"$work/nf" -seed=9 -runs=40 -crash="$work/n5.bin" "$work/deep/1-arm" > /dev/null 2>&1
check $(( $? == 0 )) "... which brings the crash back"
"$work/nf" -seed=9 -runs=39 -crash="$work/n6.bin" "$work/deep/1-arm" > /dev/null 2>&1
check $? "... and one run fewer does not crash"
"$work/nf" -seed=5 -runs=10 -crash="$work/n1.bin" "$work/seeds/1-arm" "$work/seeds/2-boom" \
    > "$work/n1.out" 2> "$work/n1.err"
check $(( $? == 0 )) "a crash that needs an earlier input is found"
[ "$(cat "$work/n1.bin" 2>/dev/null)" = "BOOM" ]
check $? "the input saved is the one that crashed (BOOM)"
"$work/nf" -crash="$work/n1-replay.bin" "$work/n1.bin" > /dev/null 2>&1
check $? "... and it runs cleanly alone"
grep -q -- "-seed=5 -runs=1 " "$work/n1.err"
check $? "the crash message gives the replay line (-seed=5 -runs=1)"
"$work/nf" -seed=5 -runs=1 -crash="$work/n2.bin" "$work/seeds/1-arm" "$work/seeds/2-boom" \
    > /dev/null 2>&1
check $(( $? == 0 )) "the replay line brings the crash back"
"$work/nf" -fork=1 -seed=5 -runs=300 -crash="$work/n2.bin" "$work/seeds/1-arm" "$work/seeds/2-boom" \
    > "$work/n2.out" 2>&1
check $? "with -fork=1 the same inputs run cleanly"
edges=$(sed -n 's/.*(\([0-9][0-9]*\) edges reached.*/\1/p' "$work/n2.out" | tail -n 1)
[ -n "$edges" ] && [ "$edges" -ge 5 ]   # start-up alone: 1
check $? "with -fork=1 the children's coverage reaches the parent (${edges:-no} edges)"
"$work/nf" -fork=1 -seed=5 -runs=300 -crash="$work/n3.bin" "$work/solo/1-arm" \
    "$work/solo/2-boom" "$work/solo/3-solo" > /dev/null 2> "$work/n3.err"
code=$?
check $(( code != 1 )) "with -fork=1 a crash ends the run with exit 1 (got $code)"
[ "$(cat "$work/n3.bin" 2>/dev/null)" = "SOLO" ]
check $? "... the input saved is SOLO"
"$work/nf" -crash="$work/n3-replay.bin" "$work/n3.bin" > /dev/null 2>&1
check $(( $? == 0 )) "... and it crashes alone"

find "$work" -delete
if [ "$fail" -ne 0 ]; then echo "fuzz driver check: FAILED"; exit 1; fi
echo "fuzz driver check: all passed"
