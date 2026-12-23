#!/usr/bin/env bash
# =============================================================================
# fetch_wordcraft.sh - WordCraft's sources (github.com/storytold/wordcraft),
# pinned, for wordcraft-cli on Kovalen (docs/RUST.md section 9, PLAN.md
# "Rust step 3").
#
# Nothing of WordCraft or of the crates it uses is in the repository:
#
#   tools/fetch_wordcraft.sh            fetch WordCraft's source tarball
#                                       (if it is not already there and
#                                       right) into external/ and check its
#                                       SHA-256
#   tools/fetch_wordcraft.sh --check    only check the tarball (no network)
#   tools/fetch_wordcraft.sh --crates SRC CARGO_HOME
#                                       fetch the crates SRC's Cargo.lock
#                                       names, for Kovalen's target and the
#                                       PC's build scripts, into CARGO_HOME
#
# The tarball: GitHub's archive of commit COMMIT, downloaded on 2026-12-23
# and compared file by file with a git clone at that commit (the same; the
# archive has no .git). GitHub makes these archives on request, so if one
# day the same commit's archive hashes otherwise, it is refused: check the
# new bytes against a clone at COMMIT before changing SHA256.
#
# The crates: `cargo fetch --locked` downloads exactly what Cargo.lock says
# and checks every crates.io crate against the SHA-256 the lock file holds
# for it; the crates from git (WordCraft's craft-libs, craft-ai-integrations,
# its egui and winit forks) are pinned to the full commit named in the lock
# file. --locked refuses to change the lock file. They stay outside git, in
# CARGO_HOME (build/wordcraft/cargo-home).
#
# WordCraft is MIT OR Apache-2.0; Kovalen takes it under MIT. The licences
# of every crate wordcraft-cli links are in docs/RUST.md section 9.4.
# WORDCRAFT_URL=<url> tries one more place first.
# =============================================================================
set -euo pipefail

COMMIT="c2505f8a8c3a44487e91463ef76d77134bc4fff4"
SHA256="df291daf583cb16d6ebbe65dd42ad59536c3ad04ef3edcd4b3e783149c984448"
DIR="${EXTERNAL_DIR:-external}"
FILE="${DIR}/wordcraft-${COMMIT}.tar.gz"
MIRRORS=(
    ${WORDCRAFT_URL:+"${WORDCRAFT_URL}"}
    "https://codeload.github.com/storytold/wordcraft/tar.gz/${COMMIT}"
)

if command -v sha256sum >/dev/null 2>&1; then
    sha256() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

if [ "${1:-}" = "--crates" ]; then
    [ $# = 3 ] || { echo "usage: fetch_wordcraft.sh --crates SRC CARGO_HOME" >&2; exit 2; }
    src="$2"
    [ -f "${src}/Cargo.lock" ] || { echo "fetch_wordcraft: ${src} has no Cargo.lock" >&2; exit 2; }
    command -v cargo >/dev/null 2>&1 ||
        { echo "fetch_wordcraft: cargo is needed (install Rust with rustup, docs/RUST.md)" >&2; exit 2; }
    mkdir -p "$3"
    # Kovalen's target, and the PC's for the build scripts and procedural
    # macros cargo runs there: nothing for Windows, macOS or the web.
    host="$(rustc -vV | sed -n 's/^host: //p')"
    [ -n "${host}" ] || { echo "fetch_wordcraft: rustc does not say its host" >&2; exit 2; }
    CARGO_HOME="$(cd "$3" && pwd)" cargo fetch --locked --quiet \
        --manifest-path "${src}/Cargo.toml" \
        --target x86_64-unknown-linux-musl --target "${host}"
    echo "fetch_wordcraft: the crates of ${src}/Cargo.lock are in $3 (checked by cargo)"
    exit 0
fi

if [ -f "${FILE}" ] && [ "$(sha256 "${FILE}")" = "${SHA256}" ]; then
    echo "fetch_wordcraft: ${FILE} is WordCraft ${COMMIT} (SHA-256 checked)"
    exit 0
fi
if [ "${1:-}" = "--check" ]; then
    echo "fetch_wordcraft: ${FILE} is missing or not WordCraft ${COMMIT}'s source archive" >&2
    exit 1
fi
command -v curl >/dev/null 2>&1 || { echo "fetch_wordcraft: curl is needed" >&2; exit 2; }

mkdir -p "${DIR}"
tmp="${FILE}.part"
for url in "${MIRRORS[@]}"; do
    rm -f "${tmp}"
    if ! curl -fsSL --retry 2 --max-time 300 -o "${tmp}" "${url}"; then
        echo "fetch_wordcraft: could not download ${url}" >&2
        continue
    fi
    got="$(sha256 "${tmp}")"
    if [ "${got}" != "${SHA256}" ]; then
        echo "fetch_wordcraft: ${url} has SHA-256 ${got}, not ${SHA256}: refused" >&2
        continue
    fi
    mv -f "${tmp}" "${FILE}"
    echo "fetch_wordcraft: WordCraft ${COMMIT} from ${url}, SHA-256 checked, in ${FILE}"
    exit 0
done
rm -f "${tmp}"
echo "fetch_wordcraft: no mirror gave WordCraft ${COMMIT}'s source archive" >&2
exit 1
