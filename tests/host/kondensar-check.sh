#!/bin/sh
# kondensar-check.sh DIR SRC - the host's own tools judge archives
# Kondensar made (on the host by tests/host/kondensar_test.c, or in
# Kovalen by src/proc/kondensar_test.c): unzip -t, tar -t, gzip -t, and
# what they extract must be SRC again. Each archive is checked when it is
# there: made.zip, made.tar, made.tar.gz (or MADE.ZIP ... as mtools names
# a file copied off FAT), made.gz (SRC/docs/readme.md), many64.zip,
# big.zip, big.tar.
set -e
dir=$1
src=$2
out=$(mktemp -d "${TMPDIR:-/tmp}/kondensar-check.XXXXXX")
trap 'rm -r "$out"' EXIT
checked=0

pick() {
    for n in "$@"; do
        [ -f "$dir/$n" ] && { echo "$dir/$n"; return; }
    done
}

same_tree() {
    if ! diff -r "$src" "$1" >"$out/diff.log" 2>&1; then
        cat "$out/diff.log"
        echo "==> $2: what the host extracts differs from the source" >&2
        exit 1
    fi
}

f=$(pick made.zip MADE.ZIP)
if [ -n "$f" ]; then
    unzip -t -q "$f" >/dev/null || { echo "==> unzip -t refuses $f" >&2; exit 1; }
    mkdir "$out/zip"
    unzip -q "$f" -d "$out/zip"
    same_tree "$out/zip" "$f"
    checked=$((checked + 1))
fi
f=$(pick made.tar MADE.TAR)
if [ -n "$f" ]; then
    tar -tf "$f" >/dev/null || { echo "==> tar -tf refuses $f" >&2; exit 1; }
    mkdir "$out/tar"
    tar -xf "$f" -C "$out/tar"
    same_tree "$out/tar" "$f"
    checked=$((checked + 1))
fi
f=$(pick made.tar.gz MADE.TAR.GZ made.tgz MADE.TGZ)
if [ -n "$f" ]; then
    gzip -t "$f" || { echo "==> gzip -t refuses $f" >&2; exit 1; }
    tar -tzf "$f" >/dev/null || { echo "==> tar -tzf refuses $f" >&2; exit 1; }
    mkdir "$out/tgz"
    tar -xzf "$f" -C "$out/tgz"
    same_tree "$out/tgz" "$f"
    checked=$((checked + 1))
fi
f=$(pick made.gz MADE.GZ)
if [ -n "$f" ]; then
    gzip -t "$f" || { echo "==> gzip -t refuses $f" >&2; exit 1; }
    gzip -dc "$f" | cmp -s - "$src/docs/readme.md" ||
        { echo "==> $f does not unpack to docs/readme.md" >&2; exit 1; }
    checked=$((checked + 1))
fi
for n in many64.zip big.zip; do
    if [ -f "$dir/$n" ]; then
        unzip -t -q "$dir/$n" >/dev/null || { echo "==> unzip -t refuses $dir/$n" >&2; exit 1; }
        checked=$((checked + 1))
    fi
done
if [ -f "$dir/big.tar" ]; then
    [ "$(tar -tvf "$dir/big.tar" | awk '{print $3}')" = 4296015872 ] ||
        { echo "==> tar does not see 4 GiB + 1 MiB in big.tar" >&2; exit 1; }
    checked=$((checked + 1))
fi
echo "==> host check: unzip, tar and gzip accept the $checked archives Kondensar made"
