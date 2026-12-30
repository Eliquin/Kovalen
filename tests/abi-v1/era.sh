#!/usr/bin/env bash
# era.sh - the stronger old-binary check (K463): abiprobe as it was built
# while the app interface was version 1, built from that commit's own
# sources - its headers, its user library, its start code and linker
# script - not from a header written out by hand (build.sh's programs).
#
#   tests/abi-v1/era.sh --can-build      prints "yes" when it can be built
#   tests/abi-v1/era.sh OUT_DIR          builds OUT_DIR/abiv1era, or says
#                                        why not (OUT_DIR/abiv1era.skipped)
#
# WHICH COMMIT. Version 1 was frozen in c1850d8 (10 December 2026, the
# first src/abi/interface/v1.lock), four days before abiprobe existed
# (f81028e, 14 December). So the probe is built from the LAST commit whose
# interface was v1 alone: 8b49635, right before v1.1.lock (8ced075, 29
# December). Its abiprobe holds every behaviour check made while v1 was
# the interface, compiled against v1's headers exactly as they stood - an
# app built then. A full commit id names its tree by hash: the sources
# can't change under it.
#
# WHERE THE SOURCES COME FROM, in order:
#   1. this repository, when its history holds the commit (a full clone);
#   2. with KOVALEN_ABI_V1_FETCH=1, that one commit fetched from the
#      repository's `origin` (depth 1, into OUT_DIR/git - never into this
#      repository's own history);
#   3. else nothing is built: OUT_DIR/abiv1era.skipped says why, the image
#      has no abiv1era, and the kernel test says it was skipped. The
#      hand-written v1 programs (build.sh) run either way.
set -euo pipefail

ERA_COMMIT=8b496357d654fdd4fcadbd6f49e209f5ff6462c6
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"

have_locally() {
    git -C "$repo" cat-file -e "$ERA_COMMIT^{commit}" 2>/dev/null
}

if [ "${1:-}" = "--can-build" ]; then
    if have_locally || [ "${KOVALEN_ABI_V1_FETCH:-0}" = "1" ]; then echo yes; else echo no; fi
    exit 0
fi

out="${1:?usage: era.sh OUT_DIR | --can-build}"
mkdir -p "$out"
out="$(cd "$out" && pwd)"
rm -f "$out/abiv1era.skipped"

# The sources: the parts the old tree's user programs are built from.
parts=(GNUmakefile src user tools res/defaults)
src="$out/src"
if [ -d "$src" ]; then find "$src" -delete; fi
mkdir -p "$src"
if have_locally; then
    echo "  V1   abiprobe of $ERA_COMMIT (from this repository's history)"
    git -C "$repo" archive "$ERA_COMMIT" "${parts[@]}" | tar -x -C "$src"
elif [ "${KOVALEN_ABI_V1_FETCH:-0}" = "1" ]; then
    url="$(git -C "$repo" remote get-url origin)"
    echo "  V1   abiprobe of $ERA_COMMIT (fetching that commit from origin)"
    if [ ! -d "$out/git" ]; then git init -q --bare "$out/git"; fi
    git -C "$out/git" fetch -q --depth=1 --filter=blob:none "$url" "$ERA_COMMIT"
    git -C "$out/git" archive "$ERA_COMMIT" "${parts[@]}" | tar -x -C "$src"
else
    msg="the v1-era abiprobe (K463) was not built: this repository's history does not hold $ERA_COMMIT (a shallow clone); use a full clone or KOVALEN_ABI_V1_FETCH=1"
    echo "  V1   note: $msg"
    echo "$msg" > "$out/abiv1era.skipped"
    exit 0
fi

# Built by the old tree's own rules (its GNUmakefile, its flags), as its
# user programs were; nothing of today's build steers it.
env -u MAKEFLAGS -u MAKELEVEL -u MFLAGS make -s -C "$src" -j"$(nproc)" build/user/bin/abiprobe
cp "$src/build/user/bin/abiprobe" "$out/abiv1era"
find "$src" -delete
