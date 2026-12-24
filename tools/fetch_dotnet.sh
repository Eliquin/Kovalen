#!/usr/bin/env bash
# =============================================================================
# fetch_dotnet.sh - the .NET SDK and the NuGet packages NativeAOT needs, for
# C# programs on Kovalen (docs/CSHARP.md, PLAN.md TK10). Build machine only:
# nothing of the SDK or of these packages ships. A C# program for Kovalen
# is compiled ahead of time on the PC into ONE ordinary static program,
# linked against Kovalen's musl; only that program goes on an image.
#
#   tools/fetch_dotnet.sh                fetch what is missing or wrong into
#                                        external/ and check every file
#   tools/fetch_dotnet.sh --check        only check (no network)
#   tools/fetch_dotnet.sh --unpack DIR   check, then unpack the SDK into DIR
#                                        and the packages into DIR/feed (the
#                                        only package source the builds
#                                        use: tools/kovalen-dotnet)
#
# Pinned:
#   - the SDK tarball by SHA-256 (taken on 2026-12-24 from the download,
#     whose SHA-512 matched the one Microsoft publishes in
#     builds.dotnet.microsoft.com/dotnet/release-metadata/10.0/releases.json);
#   - each NuGet package by version and SHA-512 (the hex of the hash
#     nuget.org's catalog publishes as packageHash, checked against it when
#     pinned; each is also author-signed by Microsoft and repository-signed
#     by nuget.org: `dotnet nuget verify --all` passed on 2026-12-24).
# The builds restore OFFLINE from DIR/feed: tools/kovalen-dotnet sets
# RestoreSources to that folder alone (which replaces every configured
# source) and keeps NuGet's caches under build/csharp, so a package that is
# not one of these cannot be restored, and the bytes restored are the ones
# checked here.
#
# Why these six packages: PublishAot for linux-musl-x64 on a linux-x64 PC
# needs the compiler's MSBuild package (Microsoft.DotNet.ILCompiler), the
# compiler itself for the PC (runtime.linux-x64...ILCompiler) and its
# target package (runtime.linux-musl-x64...ILCompiler, a dependency the
# restore insists on), the trimmer's tasks (Microsoft.NET.ILLink.Tasks),
# the NativeAOT runtime for the target (...runtime.nativeaot.linux-musl-x64:
# the GC, System.Native and the bootstrapper as static libraries), and the
# ordinary runtime pack (...runtime.linux-musl-x64), which the SDK resolves
# for any self-contained program even though NativeAOT links none of it.
# ASP.NET's pack is not fetched (DisableTransitiveFrameworkReferenceDownloads
# in user/csharp/Kovalen.props).
#
# Licences: the SDK and every package are MIT (the .NET Foundation); their
# THIRD-PARTY-NOTICES list what they include. What a program links is in
# docs/CSHARP.md section 6.
# DOTNET_SDK_URL=<url> tries one more place first for the SDK.
# =============================================================================
set -euo pipefail

SDK_VERSION="10.0.405"
RUNTIME_VERSION="10.0.16"           # the SDK's own runtime; the packages match it
SDK_SHA256="503f51433c556f1e9c7dacfd2f30d0c77fa4a4d0d9fb0d80859255a15f7fd56f"
SDK_FILE="dotnet-sdk-${SDK_VERSION}-linux-x64.tar.gz"
SDK_MIRRORS=(
    ${DOTNET_SDK_URL:+"${DOTNET_SDK_URL}"}
    "https://builds.dotnet.microsoft.com/dotnet/Sdk/${SDK_VERSION}/${SDK_FILE}"
)
# name (lower case, as nuget.org's flat container names it)  SHA-512 (hex)
PACKAGES=(
    "microsoft.dotnet.ilcompiler f483a2b39f4fd8ea55dda33e61bd8e2349c24322a97eda5a4d6ad0dbac9c6653a843b99e2c60646b8b1260256f916a3bf5aad6e261f59181791fcef4e90b208a"
    "microsoft.net.illink.tasks b2023cadc3f15cb00e3884aa214f9d91ea67a0871b95733c273b630c47976aecc1614e426b7a0ac4f39ecd9a9a77f4261ab8c5852e430b8dab3626ac8ce07caa"
    "microsoft.netcore.app.runtime.linux-musl-x64 a523e5e3417e5fba9b5c597161e9faec87d9cd2b7a2c0da5384e109bb723cf9796b633e90b1e5f985c9e5692d140d81ae1822be75c739a2ddb429de792dbf7b6"
    "microsoft.netcore.app.runtime.nativeaot.linux-musl-x64 2adde3425e57f4d81a529477280ca8bd1782e6816a69109e43141cc285e7248d2fffe6a785d6054cb335142123d3b44953aad88e5493e33f3066fa254f7bac48"
    "runtime.linux-musl-x64.microsoft.dotnet.ilcompiler 5656b4610dc1bfcfda90450777a0ac6e084f9183887a6d7a477a4d730f60f0f92d7df8adf5c603480cec826686ab6138d76b50eb7200aaaebb2e0776d85e6d08"
    "runtime.linux-x64.microsoft.dotnet.ilcompiler 803eed4775fe42171f78d4067e3b53ae16ffa99953bb58630019fc03a0d6d0bf1030471a1fe18ad3fd68d24c6f37657a6455046996537d3566f95f455ed73849"
)
DIR="${EXTERNAL_DIR:-external}"
PKG_DIR="${DIR}/dotnet-packages-${RUNTIME_VERSION}"

sha256() { sha256sum "$1" | cut -d' ' -f1; }
sha512() { sha512sum "$1" | cut -d' ' -f1; }

mode="${1:-}"
case "${mode}" in
"" | --check) [ $# -le 1 ] || { echo "usage: fetch_dotnet.sh [--check | --unpack DIR]" >&2; exit 2; } ;;
--unpack) [ $# = 2 ] || { echo "usage: fetch_dotnet.sh --unpack DIR" >&2; exit 2; } ;;
*) echo "usage: fetch_dotnet.sh [--check | --unpack DIR]" >&2; exit 2 ;;
esac

# Download $2 (one of the URLs after it) into $1, checked by the function
# named $3 against $4; a wrong file is never kept.
fetch() {
    local file="$1" check="$2" want="$3"
    shift 3
    command -v curl > /dev/null 2>&1 || { echo "fetch_dotnet: curl is needed" >&2; exit 2; }
    mkdir -p "$(dirname "${file}")"
    local url
    for url in "$@"; do
        echo "fetch_dotnet: downloading ${url}"
        if curl -fsSL --retry 3 --connect-timeout 30 -o "${file}.part" "${url}" &&
           [ "$("${check}" "${file}.part")" = "${want}" ]; then
            mv -f "${file}.part" "${file}"
            return 0
        fi
        echo "fetch_dotnet: ${url} failed or did not match its hash" >&2
        rm -f "${file}.part"
    done
    echo "fetch_dotnet: could not get $(basename "${file}") with the pinned hash" >&2
    exit 1
}

missing=0
if ! { [ -f "${DIR}/${SDK_FILE}" ] && [ "$(sha256 "${DIR}/${SDK_FILE}")" = "${SDK_SHA256}" ]; }; then
    if [ "${mode}" = "--check" ]; then
        echo "fetch_dotnet: ${DIR}/${SDK_FILE} is missing or not the pinned .NET SDK ${SDK_VERSION}" >&2
        missing=1
    else
        rm -f "${DIR}/${SDK_FILE}"
        fetch "${DIR}/${SDK_FILE}" sha256 "${SDK_SHA256}" "${SDK_MIRRORS[@]}"
    fi
fi
for entry in "${PACKAGES[@]}"; do
    name="${entry%% *}"
    want="${entry##* }"
    file="${PKG_DIR}/${name}.${RUNTIME_VERSION}.nupkg"
    if [ -f "${file}" ] && [ "$(sha512 "${file}")" = "${want}" ]; then
        continue
    fi
    if [ "${mode}" = "--check" ]; then
        echo "fetch_dotnet: ${file} is missing or not the pinned package" >&2
        missing=1
        continue
    fi
    rm -f "${file}"
    fetch "${file}" sha512 "${want}" \
        "https://api.nuget.org/v3-flatcontainer/${name}/${RUNTIME_VERSION}/${name}.${RUNTIME_VERSION}.nupkg"
done
[ "${missing}" = 0 ] || exit 1
echo "fetch_dotnet: .NET SDK ${SDK_VERSION} and ${#PACKAGES[@]} packages ${RUNTIME_VERSION} (SHA-256/SHA-512 checked)"

if [ "${mode}" = "--unpack" ]; then
    out="$2"
    # A fresh folder each time: the SDK unpacked over an old one could
    # keep files the pinned tarball does not have. (find -delete, never
    # rm -rf: the project's rule.)
    if [ -e "${out}" ]; then
        find "${out}" -depth -delete
    fi
    mkdir -p "${out}/feed"
    tar -xzf "${DIR}/${SDK_FILE}" -C "${out}"
    [ -x "${out}/dotnet" ] || { echo "fetch_dotnet: the SDK has no dotnet program" >&2; exit 1; }
    for entry in "${PACKAGES[@]}"; do
        name="${entry%% *}"
        cp "${PKG_DIR}/${name}.${RUNTIME_VERSION}.nupkg" "${out}/feed/"
    done
    echo "${SDK_VERSION} ${RUNTIME_VERSION}" > "${out}/kovalen-pinned.txt"
    echo "fetch_dotnet: unpacked into ${out}"
fi
