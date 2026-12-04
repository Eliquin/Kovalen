#!/bin/bash
# make-test-disk.sh OUT.img - a GPT disk shaped like a Windows laptop's:
#   1: EFI system partition (FAT32, 40 MiB)
#   2: "Microsoft basic data" NTFS (60 MiB) with folders, small and big
#      files, a fragmented file, a compressed file, Unicode names
#   3: "Microsoft basic data" exFAT (40 MiB) with a few files
# Needs sgdisk, mkfs.fat, mkntfs, ntfs-3g (FUSE), mkfs.exfat, exfat-fuse
# or a kernel exFAT mount. Used by the storage tests and hw-matrix.
set -euo pipefail
out="$1"
work=$(mktemp -d)
trap 'fusermount -u "$work/m" 2>/dev/null || true; rm -rf "$work"' EXIT
mkdir "$work/m"

truncate -s 150M "$out"
sgdisk -Z "$out" >/dev/null
sgdisk -n 1:2048:+40M -t 1:EF00 -c 1:"EFI system partition" \
       -n 2:0:+60M -t 2:0700 -c 2:"Basic data partition" \
       -n 3:0:+40M -t 3:0700 -c 3:"Basic data partition" "$out" >/dev/null
start() { sgdisk -i "$1" "$out" | awk '/First sector/ {print $3}'; }
size()  { sgdisk -i "$1" "$out" | awk '/Partition size/ {print $3}'; }

# 1: FAT32
truncate -s $(( $(size 1) * 512 )) "$work/p1"
mkfs.fat -F 32 -n EFI "$work/p1" >/dev/null

# 2: NTFS, filled through ntfs-3g
truncate -s $(( $(size 2) * 512 )) "$work/p2"
mkntfs -F -Q -q -L Windows "$work/p2" 2>/dev/null
ntfs-3g -o compression "$work/p2" "$work/m"
mkdir -p "$work/m/Users/Test/Documents" "$work/m/Windows/System32" "$work/m/Program Files"
echo "Hello from NTFS!" > "$work/m/Users/Test/Documents/hello.txt"
printf 'Café, naïve, 日本語\n' > "$work/m/Users/Test/Documents/unicode-é.txt"
# A 3 MiB file with a known pattern (several runs).
python3 -c "
import sys
sys.stdout.buffer.write(b''.join(i.to_bytes(4,'little') for i in range(3*1024*1024//4)))" \
    > "$work/m/Users/Test/big.bin"
# A file system writes a file in one piece when it can, so: fill the
# volume up, free every other small file, and write into the holes.
holes() {
    mkdir "$1/fill"
    for i in $(seq 1 100); do head -c 8192 /dev/urandom > "$1/fill/$i"; done
    local free
    free=$(df -B1 --output=avail "$1" | tail -1)
    head -c $(( free - 1024 * 1024 )) /dev/zero > "$1/filler" || true
    for i in $(seq 1 2 100); do rm "$1/fill/$i"; done
    sync
}
# Many entries: the directory index needs a B-tree ($INDEX_ALLOCATION).
for i in $(seq 1 150); do echo "file $i" > "$work/m/Windows/System32/file$i.dll"; done
# A file Windows "CompactOS" compressed (a WOF reparse point; its data is
# in a stream we can't read): reading it must fail, not return zeros.
touch "$work/m/Windows/System32/compact.dll"
setfattr -h -n system.ntfs_reparse_data \
    -v 0x170000801000000001000000020000000100000000000000 "$work/m/Windows/System32/compact.dll"
# A folder big enough for a B-tree three levels deep, with names whose
# order depends on case and accents (NTFS sorts them by their upper case).
mkdir "$work/m/Windows/WinSxS"
for i in $(seq -w 1 2000); do echo "$i" > "$work/m/Windows/WinSxS/f$i.manifest"; done
for n in apple Zebra _under ärger Éclair mIxEd 0digit '~tilde'; do
    echo "$n" > "$work/m/Windows/WinSxS/$n.txt"
done
# A sparse file: a hole between two bits of data.
python3 -c "
f = open('$work/m/sparse.bin', 'wb'); f.write(b'start'); f.seek(2*1024*1024); f.write(b'end'); f.close()"
# A compressed file (Windows "compress contents"), via ntfs-3g's attribute.
mkdir "$work/m/Compressed"
# A folder marked compressed (FILE_ATTRIBUTE_DIRECTORY | COMPRESSED): with
# "-o compression", ntfs-3g compresses files written into it (LZNT1, as
# Windows does).
setfattr -h -v 0x00000810 -n system.ntfs_attrib_be "$work/m/Compressed"
python3 -c "
import sys
sys.stdout.buffer.write((b'compress me please ' * 20000))" > "$work/m/Compressed/text.txt"
holes "$work/m"
head -c $(( 40 * 8192 )) /dev/zero | tr '\0' 'A' > "$work/m/frag-a.txt"
head -c $(( 40 * 8192 )) /dev/zero | tr '\0' 'B' > "$work/m/frag-b.txt"
rm -r "$work/m/filler" "$work/m/fill"
fusermount -u "$work/m"

# 3: exFAT
truncate -s $(( $(size 3) * 512 )) "$work/p3"
mkfs.exfat -L Backup "$work/p3" >/dev/null
if command -v mount.exfat-fuse >/dev/null && loop=$(losetup -f --show "$work/p3" 2>/dev/null); then
    mount.exfat-fuse "$loop" "$work/m" >/dev/null
    mkdir -p "$work/m/Photos/2024"
    echo "Hello from exFAT!" > "$work/m/readme.txt"
    python3 -c "
import sys
sys.stdout.buffer.write(b''.join(i.to_bytes(4,'little') for i in range(1024*1024//4)))" \
        > "$work/m/Photos/2024/big.bin"
    for i in $(seq 1 60); do echo "photo $i" > "$work/m/Photos/2024/IMG_$i.jpg"; done
    # Fragmented files (FAT chains, not one contiguous run).
    holes "$work/m"
    head -c $(( 40 * 8192 )) /dev/zero | tr '\0' 'C' > "$work/m/frag-c.txt"
    head -c $(( 40 * 8192 )) /dev/zero | tr '\0' 'D' > "$work/m/frag-d.txt"
    rm -r "$work/m/filler" "$work/m/fill"
    fusermount -u "$work/m"
    losetup -d "$loop"
fi

dd if="$work/p1" of="$out" bs=512 seek=$(start 1) conv=notrunc status=none
dd if="$work/p2" of="$out" bs=512 seek=$(start 2) conv=notrunc status=none
dd if="$work/p3" of="$out" bs=512 seek=$(start 3) conv=notrunc status=none
