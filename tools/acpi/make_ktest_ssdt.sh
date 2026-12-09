#!/usr/bin/env bash
# =============================================================================
# make_ktest_ssdt.sh - compile tests/acpi/ktest-ssdt.asl into the .aml the
# QEMU tests pass with -acpitable (tests/run-tests.sh). The .aml is kept in
# git, so the tests need no compiler; run this after changing the .asl.
#
# Needs ACPICA's iasl: IASL=/path/to/iasl, or iasl on the PATH. Without a
# packaged one, build it from the same ACPICA release Kovalen vendors:
#   git clone --depth 1 --branch 20260930 https://github.com/acpica/acpica
#   make -C acpica iasl        (needs bison and flex)
#   IASL=acpica/generate/unix/bin/iasl tools/acpi/make_ktest_ssdt.sh
# =============================================================================
set -euo pipefail

IASL="${IASL:-$(command -v iasl || true)}"
[ -n "${IASL}" ] && [ -x "${IASL}" ] || {
    echo "make_ktest_ssdt: no iasl (set IASL=...; see this script's comment)" >&2; exit 2; }
[ -f tests/acpi/ktest-ssdt.asl ] || {
    echo "make_ktest_ssdt: run from the repository's top" >&2; exit 2; }

TMP="$(mktemp -d)"
trap 'rm -f "${TMP}"/*; rmdir "${TMP}"' EXIT
"${IASL}" -vi -p "${TMP}/ktest-ssdt" tests/acpi/ktest-ssdt.asl > "${TMP}/log" 2>&1 || {
    cat "${TMP}/log" >&2; exit 1; }
grep -q "0 Errors, 0 Warnings" "${TMP}/log" || { cat "${TMP}/log" >&2; exit 1; }
mv -f "${TMP}/ktest-ssdt.aml" tests/acpi/ktest-ssdt.aml
echo "make_ktest_ssdt: tests/acpi/ktest-ssdt.aml ($(wc -c < tests/acpi/ktest-ssdt.aml) bytes)"
