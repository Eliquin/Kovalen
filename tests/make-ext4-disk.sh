#!/bin/bash
# make-ext4-disk.sh OUT.img - a GPT disk with four Linux volumes, made and
# filled by Linux's own tools (e2fsprogs), for the ext4 driver's tests
# (src/fs/ext4_test.c):
#   1: "Ext4Home"  64 MiB, ext4 as mkfs.ext4 makes it today (4 KiB blocks,
#                  metadata_csum, 64bit, flex_bg, journal, orphan_file...)
#   2: "Ext4Old"   32 MiB, the older style: no metadata_csum, no 64bit,
#                  group descriptors with the CRC-16 of uninit_bg
#   3: "Ext2Disk"  32 MiB, ext2: block-mapped files (indirect blocks)
#   4: "Ext4Tiny"  32 MiB, ext4 with 1 KiB blocks and inline data
# Each holds the same files (see the tree below) and MANIFEST.txt, which
# says what the kernel must find: each file's SHA-256 and size, the links'
# targets, the folders' entry counts, a few bytes of the 5 GiB sparse file.
# Needs mke2fs (with -d), debugfs, e2fsck, sgdisk, python3.
set -euo pipefail
out="$1"
work="${out}.work"
mkdir -p "$work"
find "$work" -mindepth 1 -delete

# ------------------------------------------------------------ the files --
python3 -I - "$work/tree" <<'PY'
import hashlib, os, sys
root = sys.argv[1]
os.makedirs(root)
manifest = []

def put(path, data):
    full = os.path.join(root, path)
    os.makedirs(os.path.dirname(full), exist_ok=True)
    with open(full, "wb") as f:
        f.write(data)

def sparse(path, size, pieces):
    with open(os.path.join(root, path), "wb") as f:
        for offset, data in pieces:
            f.seek(offset)
            f.write(data)
        f.truncate(size)

put("hello.txt", b"Hello from Linux!\n")
os.link(os.path.join(root, "hello.txt"), os.path.join(root, "hello-again.txt"))
put("docs/a/b/c/deep.txt", b"deep down\n")
put("docs/readme.md", b"".join(b"line %05d of the readme\n" % i for i in range(1000)))
put("empty.txt", b"")
put("secret.txt", b"only for 1234\n")
put("odd-mode.txt", b"rwx---r--\n")
put("wide-owner.txt", b"owner and group past 65535\n")
put("caf\u00e9-\u65e5\u672c\u8a9e.txt", "Unicode name: caf\u00e9 \u65e5\u672c\u8a9e\n".encode())
os.makedirs(os.path.join(root, "sticky"))
put("sticky/inside.txt", b"in a sticky folder\n")
# A folder of 600 files: an htree (dir_index) once e2fsck -D has indexed it.
for i in range(600):
    put("big-folder/entry-%04d.txt" % i, b"entry %d\n" % i)
# 300 pieces of 4 KiB with holes between them: 300 extents, more than the
# inode holds, so an extent tree of depth 1 (block maps on ext2). It ends
# with data: mke2fs 1.47.0 -d loses a trailing hole with inline_data.
sparse("many-extents.bin", 299 * 8192 + 4096,
       [(i * 8192, bytes(((i * 7 + j) & 255) for j in range(4096))) for i in range(300)])
# Holes between bits of data.
sparse("holes.bin", 1 << 20, [(0, b"A" * 100), (300000, b"B" * 100), ((1 << 20) - 5, b"CCCCC")])
# Data, then space set aside but never written (debugfs fallocate makes
# its extents "uninitialised" below), then data: reads as zeros between.
sparse("prealloc.bin", 53 * 4096, [(0, b"P" * 4096), (52 * 4096, b"Q" * 4096)])
# More than 4 GiB, nearly all hole: sizes and offsets past 32 bits.
huge = (5 << 30) + 7
sparse("huge-sparse.bin", huge, [(0, b"start"), ((4 << 30) - 4, b"-across-"), (huge - 3, b"end")])
for path, text in (("link-fast", "hello.txt"),
                   ("link-slow", "./" * 40 + "docs/a/b/c/deep.txt"),
                   ("link-dir", "docs/a"),
                   ("link-loop-a", "link-loop-b"),
                   ("link-loop-b", "link-loop-a")):
    os.symlink(text, os.path.join(root, path))
os.mkfifo(os.path.join(root, "pipe"))

for folder, dirs, files in os.walk(root):
    rel = os.path.relpath(folder, root)
    rel = "" if rel == "." else rel + "/"
    manifest.append("dir %d %s" % (len(dirs) + len(files), rel[:-1] or "."))
    for name in sorted(files):
        full = os.path.join(folder, name)
        if os.path.islink(full):
            manifest.append("link %s %s" % (rel + name, os.readlink(full)))
        elif not os.path.isfile(full):
            manifest.append("special %s" % (rel + name))
        elif os.path.getsize(full) > (64 << 20):
            manifest.append("size %d %s" % (os.path.getsize(full), rel + name))
        else:
            data = open(full, "rb").read()
            manifest.append("file %s %d %s" % (hashlib.sha256(data).hexdigest(), len(data),
                                               rel + name))
    for name in dirs:
        if os.path.islink(os.path.join(folder, name)):
            manifest.append("link %s %s" % (rel + name, os.readlink(os.path.join(folder, name))))
manifest.append("spot 0 start huge-sparse.bin")
manifest.append("spot %d -across- huge-sparse.bin" % ((4 << 30) - 4))
manifest.append("spot %d end huge-sparse.bin" % (huge - 3))
manifest.append("spot %d zero huge-sparse.bin" % (3 << 30))
manifest.append("end")
# The root also holds MANIFEST.txt itself and lost+found (mke2fs makes it).
manifest[0] = "dir %d ." % (int(manifest[0].split()[1]) + 2)
with open(os.path.join(root, "MANIFEST.txt"), "w") as f:
    f.write("\n".join(manifest) + "\n")
PY

# ------------------------------------------------------------ the volumes --
# make NAME SIZE_MIB LABEL UUID MKE2FS-OPTIONS...
make() {
    local name=$1 size=$2 label=$3 uuid=$4
    shift 4
    truncate -s "${size}M" "$work/$name"
    mke2fs -F -q -L "$label" -U "$uuid" -E root_owner=0:0 -d "$work/tree" "$@" "$work/$name"
    # Owners and modes Kovalen must show exactly as stored.
    debugfs -w -f - "$work/$name" >/dev/null 2>&1 <<EOF
sif /secret.txt uid 1234
sif /secret.txt gid 5678
sif /secret.txt mode 0100640
sif /odd-mode.txt mode 0100704
sif /wide-owner.txt uid 70000
sif /wide-owner.txt gid 80000
sif /sticky mode 041777
EOF
    # Index the big folder (htree), then make sure Linux finds it all clean.
    e2fsck -fyD "$work/$name" >/dev/null 2>&1 || true
    e2fsck -fn "$work/$name" >/dev/null 2>&1
}
make p1 64 Ext4Home 4b6f7661-6c65-6e00-0000-000000000001 -t ext4 -b 4096 -O orphan_file
make p2 32 Ext4Old 4b6f7661-6c65-6e00-0000-000000000002 -t ext4 -b 4096 \
    -O ^metadata_csum,^64bit,uninit_bg,^orphan_file
make p3 32 Ext2Disk 4b6f7661-6c65-6e00-0000-000000000003 -t ext2 -b 1024
make p4 32 Ext4Tiny 4b6f7661-6c65-6e00-0000-000000000004 -t ext4 -b 1024 -O inline_data
# Uninitialised extents (extents only: not on ext2): the middle of
# prealloc.bin becomes space set aside but never written.
for p in p1 p2 p4; do
    bs=$(dumpe2fs -h "$work/$p" 2>/dev/null | awk '/^Block size:/ {print $3}')
    debugfs -w -R "fallocate /prealloc.bin $(( 4096 / bs )) $(( 52 * 4096 / bs - 1 ))" \
        "$work/$p" >/dev/null 2>&1
    e2fsck -fn "$work/$p" >/dev/null 2>&1
done

# ------------------------------------------------------------ the disk --
rm -f "$out"
truncate -s 164M "$out"
sgdisk -Z "$out" >/dev/null
sgdisk -n 1:2048:+64M -t 1:8300 -c 1:"Ext4Home" \
       -n 2:0:+32M -t 2:8300 -c 2:"Ext4Old" \
       -n 3:0:+32M -t 3:8300 -c 3:"Ext2Disk" \
       -n 4:0:+32M -t 4:8300 -c 4:"Ext4Tiny" "$out" >/dev/null
for i in 1 2 3 4; do
    start=$(sgdisk -i "$i" "$out" | awk '/First sector/ {print $3}')
    dd if="$work/p$i" of="$out" bs=512 seek="$start" conv=notrunc,sparse status=none
done
find "$work" -mindepth 1 -delete
rmdir "$work"
