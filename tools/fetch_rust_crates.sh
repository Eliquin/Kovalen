#!/usr/bin/env bash
# =============================================================================
# fetch_rust_crates.sh - the Rust crates Kovalen patches (docs/RUST.md
# section 8): winit, softbuffer and raw-window-handle, each with a Kovalen
# back end. Fetched from crates.io at fixed versions, checked by SHA-256,
# unpacked into build/rust/crates/NAME-VERSION and patched there.
#
# Nothing of these crates is in the repository. The .crate files are kept
# in external/rust-crates/ (ignored by git); what Kovalen adds is in
# user/rust/patches/: NAME-VERSION.patch (changes to upstream files) and
# NAME-VERSION/ (new files, copied over the crate). Programs use the result
# through [patch.crates-io] in their Cargo.toml.
#
#   tools/fetch_rust_crates.sh           fetch (if needed), unpack, patch
#   tools/fetch_rust_crates.sh --check   only check the .crate files
#
# The other crates these depend on are plain crates.io crates, fetched by
# cargo itself and pinned by SHA-256 in each program's Cargo.lock.
#
# The SHA-256 of each .crate is the one crates.io's index publishes for it
# (the "cksum" field), checked on 2026-12-23. Bytes that hash otherwise are
# refused.
# =============================================================================
set -euo pipefail

CRATES=(
    "winit 0.30.13 a6755fa58a9f8350bd1e472d4c3fcc25f824ec358933bba33306d0b63df5978d"
    "softbuffer 0.4.8 aac18da81ebbf05109ab275b157c22a653bb3c12cf884450179942f81bcbf6c3"
    "raw-window-handle 0.6.2 20675572f6f24e9e76ef639bc5552774ed45f1c30e2951e1e99c59888861c539"
)
DIR="${EXTERNAL_DIR:-external}/rust-crates"
OUT="build/rust/crates"
PATCHES="user/rust/patches"

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

# fetch NAME VERSION SHA256: the .crate in $DIR, checked.
fetch() {
    local name="$1" version="$2" want="$3"
    local file="${DIR}/${name}-${version}.crate"
    if [ -f "${file}" ] && [ "$(sha256 "${file}")" = "${want}" ]; then
        return 0
    fi
    if [ "${check_only}" = 1 ]; then
        echo "fetch_rust_crates: ${file} is missing or not ${name} ${version}" >&2
        return 1
    fi
    command -v curl >/dev/null 2>&1 || { echo "fetch_rust_crates: curl is needed" >&2; return 2; }
    mkdir -p "${DIR}"
    local tmp="${file}.part"
    local url="https://static.crates.io/crates/${name}/${name}-${version}.crate"
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        rm -f "${tmp}"
        echo "fetch_rust_crates: could not download ${url}" >&2
        return 1
    fi
    local got
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${want}" ]; then
        rm -f "${tmp}"
        echo "fetch_rust_crates: ${url} has SHA-256 ${got}, not ${want}: refused" >&2
        return 1
    fi
    mv -f "${tmp}" "${file}"
    echo "fetch_rust_crates: ${name} ${version} from crates.io, SHA-256 checked"
}

# unpack NAME VERSION: a fresh copy in $OUT, patched. A failed patch leaves
# no crate behind (the build then stops at the missing crate, not later at
# a half-patched one).
unpack() {
    local name="$1" version="$2"
    local crate="${name}-${version}"
    local dest="${OUT}/${crate}"
    local tmp="${OUT}/.${crate}.new"
    mkdir -p "${OUT}"
    [ -e "${tmp}" ] && find "${tmp}" -delete
    mkdir -p "${tmp}"
    tar -xzf "${DIR}/${crate}.crate" -C "${tmp}" --no-same-owner --no-same-permissions
    [ -d "${tmp}/${crate}" ] || { echo "fetch_rust_crates: ${crate}.crate holds no ${crate}/" >&2; return 1; }
    if [ -f "${PATCHES}/${crate}.patch" ]; then
        # -F0: every line of context must match (no fuzz): a patch that no
        # longer fits the crate exactly is an error, never half-applied.
        if ! patch -s -p1 -N -F0 -d "${tmp}/${crate}" < "${PATCHES}/${crate}.patch"; then
            echo "fetch_rust_crates: ${PATCHES}/${crate}.patch does not apply" >&2
            find "${tmp}" -delete
            return 1
        fi
    fi
    if [ -d "${PATCHES}/${crate}" ]; then
        cp -R "${PATCHES}/${crate}/." "${tmp}/${crate}/"
    fi
    [ -e "${dest}" ] && find "${dest}" -delete
    mv "${tmp}/${crate}" "${dest}"
    find "${tmp}" -delete
}

check_only=0
[ "${1:-}" = "--check" ] && check_only=1
for entry in "${CRATES[@]}"; do
    read -r name version want <<< "${entry}"
    fetch "${name}" "${version}" "${want}"
    [ "${check_only}" = 1 ] || unpack "${name}" "${version}"
done
if [ "${check_only}" = 1 ]; then
    echo "fetch_rust_crates: every crate is there (SHA-256 checked)"
else
    echo "fetch_rust_crates: ${#CRATES[@]} crates unpacked and patched in ${OUT}"
fi
