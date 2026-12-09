#!/usr/bin/env bash
# =============================================================================
# build_libc_test.sh - libc-test's functional and regression tests as ONE
# program, libctest (user/musl/tests/libctest.c), built with Kovalen's musl.
#
#   tools/build_libc_test.sh <libc-test dir> <work dir> <output program>
#
# Each test is compiled as libc-test's Makefile does (its config.mak.def
# flags), then objcopy renames its `main` to lt_main_<n> and makes every
# other symbol it defines local - so a hundred tests with their own
# helpers of the same names link together. A generated table maps the
# names ("functional/argv") to those functions, and the expected
# failures (user/musl/libc-test/expected-failures.txt) become a list in
# the program. Tests in user/musl/libc-test/skip.txt are left out.
# CC is tools/kovalen-musl-gcc unless MUSL_CC says otherwise.
# =============================================================================
set -euo pipefail
SRC="${1:?usage: build_libc_test.sh <libc-test dir> <work dir> <output>}"
WORK="${2:?}"
OUT="${3:?}"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
CC="${MUSL_CC:-${HERE}/tools/kovalen-musl-gcc}"
SKIP="${HERE}/user/musl/libc-test/skip.txt"
EXPECTED="${HERE}/user/musl/libc-test/expected-failures.txt"
CFLAGS=(-pipe -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wno-unused-function
        -Wno-missing-braces -Wno-unused -Wno-overflow -Wno-unknown-pragmas
        -fno-builtin -frounding-math -Werror=implicit-function-declaration
        -Werror=implicit-int -Werror=pointer-sign -Werror=pointer-arith -O1
        -I"${SRC}/src/common")

mkdir -p "${WORK}/common" "${WORK}/tests"
skipped() { grep -qE "^$1([[:space:]]|$)" "${SKIP}"; }

# The common library (not its runner: libctest runs the tests).
common=()
for c in "${SRC}"/src/common/*.c; do
    name="$(basename "${c}" .c)"
    [ "${name}" = runtest ] && continue
    o="${WORK}/common/${name}.o"
    if [ ! -f "${o}" ] || [ "${c}" -nt "${o}" ]; then
        "${CC}" "${CFLAGS[@]}" -c -o "${o}" "${c}"
    fi
    common+=("${o}")
done

table="${WORK}/table.c"
{
    echo '/* Made by tools/build_libc_test.sh: the tests and the expected failures. */'
    echo 'struct lt_test { const char *name; int (*main)(int, char **, char **); };'
} > "${table}.new"
entries=()
objects=()
n=0
for c in $(ls "${SRC}"/src/functional/*.c "${SRC}"/src/regression/*.c | sort); do
    rel="${c#"${SRC}"/src/}"
    test="${rel%.c}"
    skipped "${test}" && continue
    sym="lt_main_${n}"
    o="${WORK}/tests/$(echo "${test}" | tr '/' '_').o"
    if [ ! -f "${o}" ] || [ "${c}" -nt "${o}" ] || [ "$0" -nt "${o}" ]; then
        "${CC}" "${CFLAGS[@]}" -c -o "${o}.tmp" "${c}"
        objcopy --redefine-sym "main=${sym}" "${o}.tmp"
        objcopy --keep-global-symbol="${sym}" "${o}.tmp"
        mv -f "${o}.tmp" "${o}"
    else
        # (The number may have moved: always rename from what it was.)
        old="$(nm "${o}" | awk '$2 == "T" && $3 ~ /^lt_main_/ { print $3 }')"
        [ "${old}" = "${sym}" ] || objcopy --redefine-sym "${old}=${sym}" "${o}"
    fi
    echo "int ${sym}(int, char **, char **);" >> "${table}.new"
    entries+=("    { \"${test}\", ${sym} },")
    objects+=("${o}")
    n=$((n + 1))
done
{
    echo 'const struct lt_test lt_tests[] = {'
    printf '%s\n' "${entries[@]}"
    echo '};'
    echo "const int lt_count = ${n};"
    echo 'const char *const lt_expected[] = {'
    { grep -vE '^[[:space:]]*(#|$)' "${EXPECTED}" || true; } | awk '{ printf "    \"%s\",\n", $1 }'
    echo '    0'
    echo '};'
} >> "${table}.new"
mv -f "${table}.new" "${table}"

"${CC}" -O2 -g -Wall -Wextra -Werror -o "${OUT}" "${HERE}/user/musl/tests/libctest.c" \
    "${table}" "${objects[@]}" "${common[@]}" -lm
echo "  LIBCTEST ${OUT}: ${n} tests"
