#!/usr/bin/env bash
#
# make test-quick: the parts of `make test` that cover what changed.
#
# What changed: every file that differs from the last commit a full
# `make test` passed on (build/last-full-test, written by `make test`),
# or from origin/Development when there is none - committed, uncommitted
# and new files alike. Each part of `make test` is chosen when a changed
# path matches its pattern below; the kernel tests without an IOMMU always
# run (unless only documents changed), and a change to the kernel's core
# or to the test machinery itself runs everything.
#
# `make test-quick` is for checking work while it goes on and before a
# merge; a release ISO still needs a full `make test`.
#
# QUICK_BASE=commit compares against another commit; QUICK_LIST=1 only
# prints what would run; QUICK_FILES="a b" uses that list of changed
# paths instead (to check the rules).
set -u
cd "$(dirname "$0")/.."

base="${QUICK_BASE:-}"
if [ -z "$base" ] && [ -s build/last-full-test ]; then
    base="$(cat build/last-full-test)"
fi
if [ -z "$base" ] || ! git cat-file -e "$base^{commit}" 2>/dev/null; then
    base="$(git rev-parse --verify -q origin/Development || git rev-parse HEAD)"
fi

if [ -n "${QUICK_FILES:-}" ]; then
    changed="$(tr ' ' '\n' <<<"$QUICK_FILES" | sed '/^$/d' | sort -u)"   # (to check the rules)
else
    changed="$( { git diff --name-only "$base"; git ls-files --others --exclude-standard; } | sort -u)"
fi
if [ -z "$changed" ]; then
    echo "test-quick: nothing changed since ${base:0:12} (the last full test); nothing to run."
    exit 0
fi

# part:pattern - a part runs when any changed path matches its pattern
# (extended regular expressions, matched against the whole list).
EVERYTHING='^(GNUmakefile|tests/(run-tests|stick-lib|quick-test)\.sh|src/(arch|mm|sched|sync|abi|test)/|src/kernel\.[ch])'
RULES=(
  "host-tests:^(src/lib/|tests/host/)"
  "test-iommu:^src/drivers/(iommu|usb|net|audio|pci|ahci|nvme|acpi)|^src/drivers/.*(pci|ahci|nvme)"
  "fuzz-check-storage:^(src/(fs|block)/|tools/fuzz/storage/|src/drivers/usb/msc)"
  "fuzz-net-quick:^(src/net/|tools/fuzz/net)"
  "test-secureboot-if-possible:^(src/(boot|security)/|tools/|tests/secureboot)"
  "test-boot-policy:^(src/(boot|security)/|tools/|tests/boot-policy)"
  "test-boot-stages:^(src/(boot|security)/|src/kernel|tests/boot-stage)"
  "test-recovery:^(src/(shell|session|fs|block|boot|security)/|user/programs/(login|accountk|securityk)|tests/recovery)"
  "test-boot-menu:^(src/boot/|tools/|tests/boot-menu)"
  "test-gpt-stick:^(src/(boot|block)/|src/fs/diskman|src/shell/disk_cmds|tools/secureboot/|tests/gpt-stick)"
  "test-secure-screen:^(src/(session|input|security)/|src/drivers/(screen|keyboard|mouse|ps2|vmmouse)|user/programs/(login|desktop|sessionk)|tests/secure-screen)"
  "test-hw-faults:^(src/(block|fs)/|src/drivers/|tests/hw-fault)"
  "test-service-kill:^(src/(proc|session)/|user/programs/(initk|sessionk|accountk|securityk|netk|diskk|desktop|terminal|service)|tests/service-kill)"
  "test-scrollback:^(src/drivers/(screen|scrollback|serial|keyboard)|src/input/|src/lib/kprintf|src/shell/|tests/scrollback)"
  "test-early-fault:^(src/(arch|boot)/|tests/early-fault)"
  "test-noaml:^(src/drivers/acpi|src/drivers/acpica/|tests/acpi/)"
  "test-csharp:^(src/proc/|src/mm/|user/csharp/|user/musl/|user/kui/|tools/(kovalen-dotnet|kovalen_dotnet|fetch_dotnet|csharp_check|kui_cs_binding)|tests/csharp/)"
)

parts=()
if ! grep -qvE '\.(md|txt)$|^docs/' <<<"$changed"; then
    echo "test-quick: only documents changed since ${base:0:12}; nothing to run."
    exit 0
fi
if grep -qE "$EVERYTHING" <<<"$changed"; then
    why="the kernel's core or the test machinery changed"
    parts=(test-plain)
    for rule in "${RULES[@]}"; do parts+=("${rule%%:*}"); done
else
    why="chosen by what changed"
    parts=(test-plain)
    for rule in "${RULES[@]}"; do
        grep -qE "${rule#*:}" <<<"$changed" && parts+=("${rule%%:*}")
    done
fi

count=$(wc -l <<<"$changed")
echo "test-quick: $count file(s) changed since ${base:0:12}; $why:"
echo "  ${parts[*]}"
[ "${QUICK_LIST:-0}" = 1 ] && exit 0

results=()
failed=0
for part in "${parts[@]}"; do
    start=$SECONDS
    echo "==> test-quick: $part"
    if make --no-print-directory "$part"; then
        results+=("  passed  $part ($((SECONDS - start)) s)")
    else
        results+=("  FAILED  $part ($((SECONDS - start)) s)")
        failed=1
        break
    fi
done

echo
echo "test-quick results (against ${base:0:12}):"
printf '%s\n' "${results[@]}"
if [ "$failed" = 1 ]; then
    echo "==> QUICK TESTS FAILED (stopped at the first failing part)"
    exit 1
fi
echo "==> QUICK TESTS PASSED (a release still needs a full make test)"
