#!/usr/bin/env python3
"""
make_seeds.py - build the seed corpora for the storage fuzzers, at build
time (nothing binary is kept in git).

    make_seeds.py OUTPUT_DIR

writes OUTPUT_DIR/{fat,exfat,ntfs,ext4,ptable,crypt,hid,usb,elf,acpi,line_edit,smbios,power,nvme,ahci}/seed-*.

A fuzzer starts from these and mutates them, so each seed should be a
small but complete example of what the parser reads: FAT32, FAT16, FAT12
and exFAT volumes with long names, folders, fragmented and contiguous files; MBR
tables with an extended chain and GPT tables with both copies; keyboard,
mouse and combined HID descriptors; configuration descriptors of
keyboards, mice and disks, with the SCSI replies of a real stick;
encrypted volume headers (block/crypt.c) with real key slots.

FAT, exFAT, the tables, HID, USB and ELF seeds are written here byte by
byte. NTFS needs mkntfs and ntfscp (package ntfs-3g) for a volume as
Windows tools make it; the hand-made NTFS volumes (HandNtfs: damaged
attribute lists, run lists, compressed files, reparse points, records,
huge sizes) are always written. ext4 needs mke2fs and e2fsck
(e2fsprogs); without them that fuzzer starts from a hand-made superblock
only.

Disk images are written in the fuzzers' SPARSE format (shim.c): only the
non-zero sectors, so mutations land on metadata.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

SECTOR = 512


# ------------------------------------------------------------- helpers --

def sparse(image, skip=lambda sector_bytes: False):
    """An image in the fuzzers' sparse format: runs of non-zero sectors."""
    total = len(image) // SECTOR
    out = bytearray(b"LSPI" + struct.pack("<I", total))
    s = 0
    while s < total:
        data = image[s * SECTOR:(s + 1) * SECTOR]
        if not any(data) or skip(data):
            s += 1
            continue
        run = 1
        while run < 16 and s + run < total:
            nxt = image[(s + run) * SECTOR:(s + run + 1) * SECTOR]
            if not any(nxt) or skip(nxt):
                break
            run += 1
        out += struct.pack("<IB", s, run) + image[s * SECTOR:(s + run) * SECTOR]
        s += run
    return bytes(out)


def write(directory, name, data):
    os.makedirs(directory, exist_ok=True)
    with open(os.path.join(directory, name), "wb") as f:
        f.write(data)


def utf16(text):
    return [ord(c) for c in text]


# --------------------------------------------------------------- FAT32 --

class Fat32:
    """A tiny FAT32 volume (the kernel accepts FAT32 of any cluster count)."""

    def __init__(self, sectors=4096, spc=1, fats=2, mirror=True):
        self.sectors, self.spc, self.fats = sectors, spc, fats
        self.reserved = 32
        clusters = (sectors - self.reserved) // spc
        self.fat_size = ((clusters + 2) * 4 + SECTOR - 1) // SECTOR
        self.data_start = self.reserved + fats * self.fat_size
        self.clusters = (sectors - self.data_start) // spc
        self.csize = spc * SECTOR
        self.img = bytearray(sectors * SECTOR)
        self.fat = [0] * (self.clusters + 2)
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = 0x0FFFFFFF | 0x08000000 | 0x04000000
        self.next = 2
        self.root = self.alloc(1)[0]
        self.dirs = {self.root: bytearray()}
        self.mirror = mirror

    def alloc(self, n, gap=0):
        got = []
        for _ in range(n):
            c = self.next
            self.next += 1 + gap
            got.append(c)
        for a, b in zip(got, got[1:]):
            self.fat[a] = b
        self.fat[got[-1]] = 0x0FFFFFFF
        return got

    def cluster_offset(self, c):
        return (self.data_start + (c - 2) * self.spc) * SECTOR

    def put_data(self, chain, data):
        for i, c in enumerate(chain):
            piece = data[i * self.csize:(i + 1) * self.csize]
            o = self.cluster_offset(c)
            self.img[o:o + len(piece)] = piece

    @staticmethod
    def checksum(short):
        s = 0
        for b in short:
            s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
        return s

    def entry(self, parent, short, attr, cluster, size, long_name=None, deleted=False):
        raw = bytearray()
        if long_name:
            units = utf16(long_name) + [0]
            while len(units) % 13:
                units.append(0xFFFF)
            pieces = [units[i:i + 13] for i in range(0, len(units), 13)]
            for order in range(len(pieces), 0, -1):
                p = pieces[order - 1]
                e = bytearray(32)
                e[0] = order | (0x40 if order == len(pieces) else 0)
                e[11] = 0x0F
                e[13] = self.checksum(short)
                for k, off in enumerate([1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30]):
                    struct.pack_into("<H", e, off, p[k])
                raw += e
        e = bytearray(32)
        e[0:11] = short
        e[11] = attr
        struct.pack_into("<HHHHHHHI", e, 14, 0x6000, 0x5A21, 0x5A21, cluster >> 16, 0x6000,
                         0x5A21, cluster & 0xFFFF, size)
        if deleted:
            e[0] = 0xE5
        raw += e
        self.dirs[parent] += raw

    def mkdir(self, parent, short, long_name=None):
        c = self.alloc(1)[0]
        self.dirs[c] = bytearray()
        self.entry(c, b".          ", 0x10, c, 0)
        self.entry(c, b"..         ", 0x10, 0 if parent == self.root else parent, 0)
        self.entry(parent, short, 0x10, c, 0, long_name)
        return c

    def file(self, parent, short, data, long_name=None, gap=0):
        if data:
            chain = self.alloc((len(data) + self.csize - 1) // self.csize, gap)
            self.put_data(chain, data)
            first = chain[0]
        else:
            first = 0
        self.entry(parent, short, 0x20, first, len(data), long_name)

    def finish(self, label=b"FUZZVOL    "):
        for c, raw in self.dirs.items():
            # Directories that outgrow their cluster get more clusters.
            need = max(1, (len(raw) + self.csize - 1) // self.csize)
            chain = [c]
            while len(chain) < need:
                extra = self.alloc(1)[0]
                self.fat[chain[-1]] = extra
                chain.append(extra)
            self.put_data(chain, bytes(raw))
        b = bytearray(SECTOR)
        b[0:3] = b"\xEB\x58\x90"
        b[3:11] = b"MSWIN4.1"
        struct.pack_into("<HBHBHHBHHHII", b, 11, SECTOR, self.spc, self.reserved, self.fats,
                         0, 0, 0xF8, 0, 32, 64, 0, self.sectors)
        struct.pack_into("<IHHIHH", b, 36, self.fat_size, 0 if self.mirror else 0x81, 0,
                         self.root, 1, 6)
        b[64] = 0x80
        b[66] = 0x29
        struct.pack_into("<I", b, 67, 0x12345678)
        b[71:82] = label
        b[82:90] = b"FAT32   "
        b[510:512] = b"\x55\xAA"
        self.img[0:SECTOR] = b
        self.img[6 * SECTOR:7 * SECTOR] = b
        info = bytearray(SECTOR)
        struct.pack_into("<I", info, 0, 0x41615252)
        struct.pack_into("<III", info, 484, 0x61417272, self.clusters + 1 - self.next,
                         self.next)
        struct.pack_into("<I", info, 508, 0xAA550000)
        self.img[SECTOR:2 * SECTOR] = info
        fat = b"".join(struct.pack("<I", v) for v in self.fat)
        for i in range(self.fats):
            o = (self.reserved + i * self.fat_size) * SECTOR
            self.img[o:o + len(fat)] = fat
        return bytes(self.img)


class Fat1216(Fat32):
    """A tiny FAT12 or FAT16 volume: 12- or 16-bit FAT entries, and the root
    directory in a fixed region (root_entries of them) after the FATs. The
    driver tells them apart by the cluster count alone: under 4085 is FAT12,
    so `bits` must agree with `sectors`."""

    def __init__(self, bits, sectors, root_entries=64, spc=1):
        self.bits, self.sectors, self.spc, self.fats = bits, sectors, spc, 2
        self.reserved = 1
        self.root_entries = root_entries
        root_sectors = (root_entries * 32 + SECTOR - 1) // SECTOR
        clusters = (sectors - self.reserved - root_sectors) // spc
        self.fat_size = ((clusters + 2) * bits // 8 + 2 + SECTOR - 1) // SECTOR
        self.root_start = self.reserved + 2 * self.fat_size
        self.data_start = self.root_start + root_sectors
        self.clusters = (sectors - self.data_start) // spc
        assert (self.clusters < 4085) == (bits == 12) and self.clusters < 65525
        self.csize = spc * SECTOR
        self.img = bytearray(sectors * SECTOR)
        self.eoc = (1 << bits) - 1
        self.fat = [0] * (self.clusters + 2)
        self.fat[0] = self.eoc & ~0xFF | 0xF8
        self.fat[1] = self.eoc if bits == 12 else 0xFFFF
        self.next = 2
        self.root = 1                   # what the driver calls the fixed root
        self.dirs = {self.root: bytearray()}
        self.mirror = True

    def alloc(self, n, gap=0):
        got = super().alloc(n, gap)
        self.fat[got[-1]] = self.eoc
        return got

    def mkdir(self, parent, short, long_name=None):
        c = self.alloc(1)[0]
        self.dirs[c] = bytearray()
        self.entry(c, b".          ", 0x10, c, 0)
        self.entry(c, b"..         ", 0x10, 0 if parent == self.root else parent, 0)
        self.entry(parent, short, 0x10, c, 0, long_name)
        return c

    def finish(self, label=b"FUZZVOL    "):
        root = self.dirs.pop(self.root)
        o = self.root_start * SECTOR
        self.img[o:o + len(root)] = root[:self.root_entries * 32]
        for c, raw in self.dirs.items():
            need = max(1, (len(raw) + self.csize - 1) // self.csize)
            chain = [c]
            while len(chain) < need:
                extra = self.alloc(1)[0]
                self.fat[chain[-1]] = extra
                chain.append(extra)
            self.put_data(chain, bytes(raw))
        b = bytearray(SECTOR)
        b[0:3] = b"\xEB\x3C\x90"
        b[3:11] = b"MSWIN4.1"
        struct.pack_into("<HBHBHHBHHHI", b, 11, SECTOR, self.spc, self.reserved, self.fats,
                         self.root_entries, self.sectors if self.sectors < 65536 else 0,
                         0xF8, self.fat_size, 32, 64, 0)
        if self.sectors >= 65536:
            struct.pack_into("<I", b, 32, self.sectors)
        b[36] = 0x80
        b[38] = 0x29
        struct.pack_into("<I", b, 39, 0x12161216)
        b[43:54] = label
        b[54:62] = b"FAT12   " if self.bits == 12 else b"FAT16   "
        b[510:512] = b"\x55\xAA"
        self.img[0:SECTOR] = b
        fat = bytearray()
        if self.bits == 16:
            fat = b"".join(struct.pack("<H", v) for v in self.fat)
        else:
            entries = self.fat + [0]
            for i in range(0, len(self.fat), 2):
                pair = entries[i] | entries[i + 1] << 12
                fat += pair.to_bytes(3, "little")
        for i in range(self.fats):
            o = (self.reserved + i * self.fat_size) * SECTOR
            self.img[o:o + len(fat)] = fat[:self.fat_size * SECTOR]
        return bytes(self.img)


def fat1216_volume(bits, sectors, root_entries):
    v = Fat1216(bits, sectors, root_entries)
    v.entry(v.root, b"FUZZVOL    ", 0x08, 0, 0)
    v.file(v.root, b"HELLO   TXT", b"hello from a fuzzed FAT%d disk\n" % bits)
    # Long enough that a FAT12 chain crosses cluster 341, whose entry
    # starts in the FAT's first sector and ends in its second (zeros after
    # the first sector, which the sparse seed leaves out).
    v.file(v.root, b"SPAN    BIN", b"span" * 128 + bytes(399 * SECTOR),
           "A file across the boundary.bin")
    v.file(v.root, b"FRAG    BIN", bytes((i * 7) & 255 for i in range(3000)), gap=1)
    v.entry(v.root, b"GONE    TXT", 0x20, 0, 0, deleted=True)
    sub = v.mkdir(v.root, b"SUBDIR~1   ", "Sub directory")
    for i in range(20):
        v.file(sub, ("F%07d" % i).encode() + b"DAT", b"y" * (i * 29), "file number %d" % i)
    return v.finish()


def fat_seeds(out):
    v = Fat32()
    v.entry(v.root, b"FUZZVOL    ", 0x08, 0, 0)
    v.file(v.root, b"HELLO   TXT", b"hello from a fuzzed disk\n")
    v.file(v.root, b"ALONGF~1TXT", bytes(range(256)) * 10, "A long file name, with spaces.txt")
    v.file(v.root, b"EMPTY      ", b"")
    v.file(v.root, b"FRAG    BIN", bytes((i * 7) & 255 for i in range(3000)), gap=1)
    v.entry(v.root, b"GONE    TXT", 0x20, 0, 0, deleted=True)
    sub = v.mkdir(v.root, b"SUBDIR~1   ", "Sub directory")
    v.file(sub, b"INNER   TXT", b"inside\n" * 100, "Inner file été.txt")
    deeper = v.mkdir(sub, b"DEEPER     ")
    for i in range(12):
        v.file(deeper, ("F%07d" % i).encode() + b"DAT", b"x" * (i * 37), "file number %d" % i)
    kovalen = v.mkdir(v.root, b"KOVALEN    ", "Kovalen")
    home = v.mkdir(kovalen, b"HOME       ", "Home")
    alice = v.mkdir(home, b"ALICE      ", "alice")
    v.file(alice, b"NOTES   TXT", b"alice's notes\n")
    write(out, "seed-small", sparse(v.finish()))

    w = Fat32(sectors=8192, spc=8, mirror=False)
    w.file(w.root, b"BIG     BIN", bytes(i & 255 for i in range(9000)), "a big file.bin")
    d = w.mkdir(w.root, b"DIR        ", "Folder")
    w.file(d, b"A       TXT", b"a")
    write(out, "seed-4k", sparse(w.finish()))

    # FAT12 (2 MiB, a 32-entry root) and FAT16 (5 MiB: just past FAT12's
    # 4084 clusters).
    write(out, "seed-fat12", sparse(fat1216_volume(12, 4096, 32)))
    write(out, "seed-fat16", sparse(fat1216_volume(16, 10240, 64)))

    # The damage G5 tests (src/fs/fat_damage_test.c), as starting points:
    # a file chain looping back into itself past its head, a folder chain
    # looping, two files sharing a tail, long names with unpaired UTF-16
    # surrogates, and FAT #2 differing from FAT #1.
    write(out, "regress-loop-mid", sparse(fat_damaged("loop-mid")))
    write(out, "regress-dir-loop", sparse(fat_damaged("dir-loop")))
    write(out, "regress-cross-link", sparse(fat_damaged("cross-link")))
    write(out, "regress-surrogates", sparse(fat_damaged("surrogates")))
    write(out, "regress-fat-copies", sparse(fat_damaged("fat-copies")))


def fat_damaged(kind):
    v = Fat32()
    v.file(v.root, b"KEEP    TXT", b"kept\n" * 50)
    if kind == "loop-mid":
        chain = v.alloc(3)
        v.put_data(chain, bytes(range(256)) * 6)
        v.entry(v.root, b"LOOP    BIN", 0x20, chain[0], 1536)
        v.fat[chain[2]] = chain[1]
    elif kind == "dir-loop":
        sub = v.mkdir(v.root, b"SUB        ")
        for i in range(20):
            v.file(sub, ("F%02d     TXT" % i).encode(), b"x")
    elif kind == "cross-link":
        a = v.alloc(3)
        v.put_data(a, b"A" * 1536)
        v.entry(v.root, b"A       BIN", 0x20, a[0], 1536)
        b = v.alloc(3)
        v.put_data(b, b"B" * 1536)
        v.entry(v.root, b"B       BIN", 0x20, b[0], 1536)
        v.fat[b[0]] = a[1]
    elif kind == "surrogates":
        v.file(v.root, b"HIGHSU~1TXT", b"high", "high\ud800surrogate.txt")
        v.file(v.root, b"LOWSUR~1TXT", b"low", "\udc00ow surrogate.txt")
        v.file(v.root, b"PAIRED~1TXT", b"pair", "paired \ud83d\ude00.txt")
    image = bytearray(v.finish())
    if kind == "dir-loop":
        # The folder outgrew its cluster in finish(): its second points back.
        sub_first = [c for c in v.dirs if c != v.root][0]
        second = v.fat[sub_first]
        for copy in range(v.fats):
            at = (v.reserved + copy * v.fat_size) * SECTOR + second * 4
            image[at:at + 4] = struct.pack("<I", sub_first)
    if kind == "fat-copies":
        at = (v.reserved + v.fat_size) * SECTOR + 2 * 4
        image[at:at + 4] = struct.pack("<I", 0x0FFFFFF7)      # FAT #2: root "bad"
    return bytes(image)


# --------------------------------------------------------------- exFAT --

def exfat_seeds(out):
    write(out, "seed-exfat", exfat_image(False))
    # Regression: a chained file whose FAT chain loops back on itself,
    # with a size of 2^50 bytes. Reading near its end once walked the loop
    # ~2^38 times (a hang); now the walk stops at the cluster count.
    write(out, "regress-loop", exfat_image(True))
    # The damage G5 tests (src/fs/exfat_damage_test.c): two files sharing
    # clusters, the bitmap calling a file's clusters free, a wrong
    # SetChecksum, a SecondaryCount running into the next set, a name
    # entry missing, and names with unpaired UTF-16 surrogates.
    for damage in ("cross-link", "bitmap-free", "bad-checksum", "secondary-count",
                   "name-missing", "surrogates"):
        write(out, "regress-" + damage, exfat_image(False, damage))


def exfat_image(looping, damage=None):
    sectors, shift = 8192, 3                       # 4 MiB, 4 KiB clusters
    csize = SECTOR << shift
    fat_sector, fat_len = 128, 64
    heap = 256
    count = (sectors - heap) >> shift
    img = bytearray(sectors * SECTOR)
    fat = [0xFFFFFFF8, 0xFFFFFFFF] + [0] * count
    nxt = [2]

    def alloc(n, chained=True):
        first = nxt[0]
        nxt[0] += n
        if chained:
            for i in range(n):
                fat[first + i] = first + i + 1 if i + 1 < n else 0xFFFFFFFF
        return first

    def put(cluster, data):
        o = (heap + ((cluster - 2) << shift)) * SECTOR
        img[o:o + len(data)] = data

    def entry_set(name, attributes, first, size, contiguous):
        units = utf16(name)
        names = (len(units) + 14) // 15
        s = bytearray(32 * (2 + names))
        s[0], s[1] = 0x85, 1 + names
        struct.pack_into("<H", s, 4, attributes)
        struct.pack_into("<II", s, 8, 0x5A216000, 0x5A216000)
        s[32], s[33] = 0xC0, 0x01 | (0x02 if contiguous else 0)
        s[35] = len(units)
        struct.pack_into("<QIQ", s, 40, size, 0, size)
        struct.pack_into("<IQ", s, 52, first, size)
        for i, u in enumerate(units):
            o = 64 + (i // 15) * 32
            s[o] = 0xC1
            struct.pack_into("<H", s, o + 2 + (i % 15) * 2, u)
        checksum = 0
        for i, b in enumerate(s):
            if i in (2, 3):
                continue
            checksum = (((checksum >> 1) | ((checksum & 1) << 15)) + b) & 0xFFFF
        struct.pack_into("<H", s, 2, checksum)
        return bytes(s)

    bitmap = alloc(1)
    upcase_table = []
    for c in range(128):
        upcase_table.append(c - 32 if ord("a") <= c <= ord("z") else c)
    upcase_table += [0xFFFF, 0xFF80]               # the rest map to themselves
    up_bytes = b"".join(struct.pack("<H", u) for u in upcase_table)
    upcase = alloc(1)
    put(upcase, up_bytes)
    root = alloc(2)
    file1 = alloc(2, chained=False)
    data1 = bytes(i & 255 for i in range(6000))
    put(file1, data1)
    file2 = alloc(3)
    data2 = b"chained " * 1200
    put(file2, data2)
    sub = alloc(1)
    inner = alloc(1, chained=False)
    put(inner, b"inner file\n")

    r = bytearray()
    label = utf16("FUZZ EXFAT")
    e = bytearray(32)
    e[0], e[1] = 0x83, len(label)
    for i, u in enumerate(label):
        struct.pack_into("<H", e, 2 + 2 * i, u)
    r += e
    e = bytearray(32)
    e[0] = 0x81
    struct.pack_into("<IQ", e, 20, bitmap, (count + 7) // 8)
    r += e
    e = bytearray(32)
    e[0] = 0x82
    up_sum = 0
    for byte in up_bytes:
        up_sum = (((up_sum >> 1) | ((up_sum & 1) << 31)) + byte) & 0xFFFFFFFF
    struct.pack_into("<I", e, 4, up_sum)
    struct.pack_into("<IQ", e, 20, upcase, len(up_bytes))
    r += e
    r += entry_set("contiguous file.bin", 0x20, file1, len(data1), True)
    r += entry_set("Chained File é.txt", 0x20, file2,
                   (1 << 50) if looping else len(data2), False)
    if looping:
        fat[file2 + 2] = file2
    r += entry_set("A folder", 0x10, sub, csize, True)
    r += entry_set("empty", 0x20, 0, 0, True)
    if damage == "cross-link":
        r += entry_set("shares.bin", 0x20, file1 + 1, 4096, True)
    elif damage == "surrogates":
        r += entry_set("high\ud800surrogate.txt", 0x20, 0, 0, True)
        r += entry_set("\udc00ow surrogate.txt", 0x20, 0, 0, True)
    elif damage in ("bad-checksum", "secondary-count", "name-missing"):
        # The second file's set: after the label, bitmap and upcase table
        # entries and the first file's four ("contiguous file.bin" has
        # two name entries).
        at = 32 * 7
        assert r[at] == 0x85
        if damage == "bad-checksum":
            r[at + 2] ^= 0x5A
        elif damage == "secondary-count":
            r[at + 1] += 1
        else:
            r[at + 64] = 0x41
    put(root, bytes(r))
    put(sub, entry_set("inner.txt", 0x20, inner, 11, True))
    used = nxt[0] - 2
    bits = bytearray((count + 7) // 8)
    for i in range(used):
        bits[i // 8] |= 1 << (i % 8)
    if damage == "bitmap-free":
        for c in (file2, file2 + 1):               # the chained file's first two
            bits[(c - 2) // 8] &= ~(1 << ((c - 2) % 8)) & 0xFF
    put(bitmap, bytes(bits))

    b = bytearray(SECTOR)
    b[0:3] = b"\xEB\x76\x90"
    b[3:11] = b"EXFAT   "
    struct.pack_into("<QQIIIIIIHH", b, 0x40, 0, sectors, fat_sector, fat_len, heap, count,
                     root, 0x1234ABCD, 0x0100, 0)
    b[0x6C], b[0x6D], b[0x6E] = 9, shift, 1
    b[510:512] = b"\x55\xAA"
    img[0:SECTOR] = b
    # The boot region's checksum (sectors 0-10, without VolumeFlags and
    # PercentInUse) fills sector 11: a volume Kovalen would write to.
    boot_sum = 0
    for i, byte in enumerate(img[:11 * SECTOR]):
        if i in (0x6A, 0x6B, 0x70):
            continue
        boot_sum = (((boot_sum >> 1) | ((boot_sum & 1) << 31)) + byte) & 0xFFFFFFFF
    img[11 * SECTOR:12 * SECTOR] = struct.pack("<I", boot_sum) * (SECTOR // 4)
    fat_bytes = b"".join(struct.pack("<I", v) for v in fat)
    img[fat_sector * SECTOR:fat_sector * SECTOR + len(fat_bytes)] = fat_bytes
    return sparse(bytes(img))


# ---------------------------------------------------------------- NTFS --

def ntfs_attrs(record):
    """(offset, type, length) of each attribute of an MFT record."""
    p = struct.unpack_from("<H", record, 0x14)[0]
    while p + 8 <= len(record):
        kind, length = struct.unpack_from("<II", record, p)
        if kind == 0xFFFFFFFF or length < 16:
            return
        yield p, kind, length
        p += length


def ntfs_regressions(image):
    """Damaged copies of a real NTFS image, for bugs found in review."""
    cluster = SECTOR * image[0x0D]
    mft = struct.unpack_from("<Q", image, 0x30)[0] * cluster
    record_size = 1024

    # 1. The root folder's index root says "index blocks of 0 bytes", its
    #    last entry points to a subnode, and there is no index allocation
    #    to hold one: looking a name up divided by the block size.
    img = bytearray(image)
    root = mft + 5 * record_size
    rec = img[root:root + record_size]
    for p, kind, length in list(ntfs_attrs(rec)):
        if kind == 0xA0:
            struct.pack_into("<I", img, root + p, 0xF0)     # hide $INDEX_ALLOCATION
        if kind == 0x90:
            value = p + struct.unpack_from("<H", rec, p + 0x14)[0]
            struct.pack_into("<I", img, root + value + 8, 0)    # block size 0
            first = struct.unpack_from("<I", rec, value + 0x10)[0]
            e = value + 0x10 + first
            # Walk to the last entry and give it a subnode.
            while True:
                elen, _key, flags = struct.unpack_from("<HHH", img, root + e + 8)
                if flags & 2 or elen < 0x10:
                    break
                e += elen
            struct.pack_into("<H", img, root + e + 0xC, 3)
    yield "regress-zero-block", bytes(img)

    # 2. Record 0 ($MFT) claims 16 KiB used in a 1 KiB record, and its
    #    first attribute is a "$DATA" 8 KiB long with its run list 4 KiB
    #    in: the run list was read from past the end of the record buffer.
    img = bytearray(image)
    first = struct.unpack_from("<H", img, mft + 0x14)[0]
    struct.pack_into("<I", img, mft + 0x18, 0x4000)
    struct.pack_into("<IIB", img, mft + first, 0x80, 0x2000, 1)
    struct.pack_into("<H", img, mft + first + 0x20, 0x1000)     # run list 4 KiB in
    yield "regress-used", bytes(img)


def ntfs_seeds(out):
    ntfs_handmade_seeds(out)
    mkntfs, ntfscp = shutil.which("mkntfs"), shutil.which("ntfscp")
    if mkntfs is None:
        for d in ("/usr/sbin", "/sbin"):
            if os.path.exists(d + "/mkntfs"):
                mkntfs = d + "/mkntfs"
            if os.path.exists(d + "/ntfscp"):
                ntfscp = d + "/ntfscp"
    made = False
    if mkntfs:
        with tempfile.TemporaryDirectory() as tmp:
            img = os.path.join(tmp, "ntfs.img")
            with open(img, "wb") as f:
                f.truncate(2 << 20)
            r = subprocess.run([mkntfs, "-F", "-q", "-s", "512", "-c", "512", "-H", "0",
                                "-S", "0", "-p", "0", "-L", "FUZZNTFS", img],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if r.returncode == 0:
                if ntfscp:
                    # Enough files that the root index needs INDX blocks.
                    for i in range(16):
                        src = os.path.join(tmp, "f%d" % i)
                        with open(src, "wb") as f:
                            f.write(b"%d\n" % i)
                        subprocess.run([ntfscp, "-f", img, src,
                                        "A file with a long name %02d.txt" % i],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                data = open(img, "rb").read()

                def boring(sector):
                    # $LogFile's 0xFF pages and $UpCase's identity table:
                    # big, and our driver hardly reads them.
                    if sector == b"\xff" * SECTOR:
                        return True
                    words = struct.unpack("<256H", sector)
                    return all(words[i + 1] - words[i] in (0, 1) for i in range(255)) and \
                        words[0] != 0 and words[255] - words[0] > 200
                write(out, "seed-ntfs", sparse(data, boring))
                for name, bad in ntfs_regressions(data):
                    write(out, name, sparse(bad, boring))
                made = True
    if not made:
        print("note: no mkntfs; the NTFS fuzzer starts from the hand-made volumes", file=sys.stderr)
        b = bytearray(SECTOR)
        b[0:3] = b"\xEB\x52\x90"
        b[3:11] = b"NTFS    "
        struct.pack_into("<HB", b, 11, SECTOR, 1)
        struct.pack_into("<QQQ", b, 0x28, 4095, 16, 2)
        b[0x40], b[0x44] = 0xF6, 0xF4
        b[510:512] = b"\x55\xAA"
        img = bytearray(4096 * SECTOR)
        img[0:SECTOR] = b
        write(out, "seed-boot", sparse(bytes(img)))


class HandNtfs:
    """A small NTFS made by hand, as src/fs/ntfs_test.c makes it (the two
    are kept alike): 512-byte clusters, 1 KiB records, a root folder of
    folders, each holding files damaged in one way (G5): attribute lists
    (a piece twice, backwards, past the MFT, missing), run lists (length
    0, cluster past the volume, length near 2^64, below 0, cut short),
    compressed files (the last unit cut by the file's end, chunks that
    claim too much, a unit far too big), reparse points (a link, a
    junction, a WOF file), damaged records (torn, wrong fixup count, an
    attribute longer than its record, a value outside its attribute,
    `used` past the record, not in use) and sizes near 2^63 and 2^64."""

    CS, RS, SECTORS, MFT_LCN, MFT_RECORDS = 512, 1024, 8192, 16, 96

    def __init__(self):
        self.img = bytearray(self.SECTORS * SECTOR)
        self.next_cluster = self.MFT_LCN + self.MFT_RECORDS * self.RS // self.CS + 16

    def take(self, n):
        first = self.next_cluster
        self.next_cluster += n
        return first

    def fill(self, lcn, clusters, seed):
        start = lcn * self.CS
        for i in range(clusters * self.CS):
            self.img[start + i] = (seed + i % 251) & 0xFF

    def at(self, n):
        return self.MFT_LCN * self.CS + n * self.RS

    # -- records --
    def record(self, n, attrs, directory=False):
        """Write record n from a list of attribute byte strings."""
        r = bytearray(self.RS)
        r[0:4] = b"FILE"
        struct.pack_into("<HH", r, 4, 0x30, self.RS // 512 + 1)
        struct.pack_into("<HHHH", r, 0x10, 1, 1, 0x38, 1 | (2 if directory else 0))
        struct.pack_into("<I", r, 0x1C, self.RS)
        struct.pack_into("<I", r, 0x2C, n)
        p = 0x38
        for i, a in enumerate(attrs):
            a = bytearray(a)
            struct.pack_into("<H", a, 0xE, i)
            r[p:p + len(a)] = a
            p += len(a)
        struct.pack_into("<I", r, p, 0xFFFFFFFF)
        struct.pack_into("<I", r, 0x18, p + 8)
        struct.pack_into("<H", r, 0x28, len(attrs))
        struct.pack_into("<H", r, 0x30, 1)
        for i in range(1, self.RS // 512 + 1):
            end = i * 512 - 2
            r[0x30 + 2 * i:0x32 + 2 * i] = r[end:end + 2]
            struct.pack_into("<H", r, end, 1)
        self.img[self.at(n):self.at(n) + self.RS] = r

    @staticmethod
    def resident(kind, value, name=""):
        value_at = (0x18 + 2 * len(name) + 7) & ~7
        length = (value_at + len(value) + 7) & ~7
        a = bytearray(length)
        struct.pack_into("<IIBBH", a, 0, kind, length, 0, len(name), 0x18)
        struct.pack_into("<IH", a, 0x10, len(value), value_at)
        a[0x18:0x18 + 2 * len(name)] = name.encode("utf-16-le")
        a[value_at:value_at + len(value)] = value
        return bytes(a)

    @staticmethod
    def runs(pairs):
        """(lcn or None for a hole, length) pairs, encoded."""
        out, previous = bytearray(), 0
        for lcn, length in pairs:
            ls = max(1, (length.bit_length() + 7) // 8)
            body = length.to_bytes(ls, "little")
            os_ = 0
            if lcn is not None:
                delta, previous = lcn - previous, lcn
                os_ = 1
                while not -(1 << (8 * os_ - 1)) <= delta < (1 << (8 * os_ - 1)):
                    os_ += 1
                body += (delta & ((1 << (8 * os_)) - 1)).to_bytes(os_, "little")
            out += bytes([ls | os_ << 4]) + body
        return bytes(out + b"\0")

    def nonresident(self, kind, runs, size, initialized=None, flags=0, unit=0, vcn=0,
                    last_vcn=None):
        initialized = size if initialized is None else initialized
        at = 0x48 if flags & 1 else 0x40
        length = (at + len(runs) + 7) & ~7
        a = bytearray(length)
        struct.pack_into("<IIBBHHH", a, 0, kind, length, 1, 0, at, flags, 0)
        struct.pack_into("<QQHH", a, 0x10, vcn, vcn if last_vcn is None else last_vcn, at, unit)
        allocated = (size + self.CS - 1) // self.CS * self.CS % (1 << 64)   # (as C wraps)
        struct.pack_into("<QQQ", a, 0x28, allocated, size, initialized)
        a[at:at + len(runs)] = runs
        return bytes(a)

    @staticmethod
    def std():
        v = bytearray(0x48)
        struct.pack_into("<QQ", v, 0, 132000000000000000, 132000000000000000)
        return HandNtfs.resident(0x10, bytes(v))

    def directory(self, n, parent, entries, reparse_tag=0):
        """entries: (name, record, is_dir, size)."""
        entries = sorted(entries, key=lambda e: e[0].upper())
        value = bytearray(0x20)
        struct.pack_into("<IIIB", value, 0, 0x30, 1, 4096, 1)
        for name, record, is_dir, size in entries:
            key = 0x42 + 2 * len(name)
            length = (0x10 + key + 7) & ~7
            e = bytearray(length)
            struct.pack_into("<QHH", e, 0, record | 1 << 48, length, key)
            fn = bytearray(key)
            struct.pack_into("<QQQ", fn, 0, parent | 1 << 48, 132000000000000000,
                             132000000000000000)
            struct.pack_into("<QQI", fn, 0x28, size, size, 0x10000000 if is_dir else 0x20)
            fn[0x40], fn[0x41] = len(name), 1
            fn[0x42:] = name.encode("utf-16-le")
            e[0x10:0x10 + key] = fn
            value += e
        value += struct.pack("<QHHHH", 0, 0x10, 0, 2, 0)
        struct.pack_into("<III", value, 0x10, 0x10, len(value) - 0x10, len(value) - 0x10)
        attrs = [self.std()]
        if reparse_tag:
            attrs.append(self.resident(0xC0, struct.pack("<I", reparse_tag) + bytes(12)))
        attrs.append(self.resident(0x90, bytes(value), "$I30"))
        self.record(n, attrs, directory=True)

    @staticmethod
    def lznt1_run_of(c, token=0x0FFC):
        return bytes([0x03, 0xB0, 0x02, c]) + struct.pack("<H", token)

    def build(self, folders=("ok", "big", "comp", "list", "runs", "rec", "rep")):
        S = struct
        img = self.img
        b = bytearray(SECTOR)
        b[0:3] = b"\xEB\x52\x90"
        b[3:11] = b"NTFS    "
        S.pack_into("<HB", b, 0x0B, 512, self.CS // 512)
        S.pack_into("<QQQ", b, 0x28, self.SECTORS - 1, self.MFT_LCN, self.MFT_LCN + 64)
        b[0x40], b[0x44] = 0xF6, 0xF4
        S.pack_into("<Q", b, 0x48, 0x1234ABCD5678EF00)
        b[510:512] = b"\x55\xAA"
        img[0:SECTOR] = b
        mft = self.MFT_RECORDS * self.RS
        self.record(0, [self.std(), self.nonresident(
            0x80, self.runs([(self.MFT_LCN, mft // self.CS)]), mft,
            last_vcn=mft // self.CS - 1)])
        self.record(3, [self.resident(0x60, "KTNTFS".encode("utf-16-le"))])
        n = iter(range(24, self.MFT_RECORDS))
        root = []
        small = lambda r, text: self.record(r, [self.std(), self.resident(0x80, text)])

        def data(r, pairs, size, **kw):
            clusters = sum(length for _, length in pairs)
            self.record(r, [self.std(), self.nonresident(0x80, self.runs(pairs), size,
                                                         last_vcn=clusters - 1, **kw)])

        def raw(r, runs, size):
            self.record(r, [self.std(), self.nonresident(0x80, runs, size)])

        def folder(name, files):
            d = next(n)
            root.append((name, d, True, 0))
            made = [(fname, next(n), False, size) for fname, size in files]
            self.directory(d, 5, made)
            return {fname: r for fname, r, _, _ in made}

        if "ok" in folders:
            f = folder("ok", [("a.txt", 10), ("big.bin", 1500), ("init.bin", 1024)])
            small(f["a.txt"], b"hello ntfs")
            lcn = self.take(3)
            self.fill(lcn, 3, 7)
            data(f["big.bin"], [(lcn, 3)], 1500)
            lcn = self.take(2)
            self.fill(lcn, 2, 9)
            data(f["init.bin"], [(lcn, 2)], 1024, initialized=600)
        if "big" in folders:
            f = folder("big", [("huge", 0), ("max", 0)])
            lcn = self.take(1)
            self.fill(lcn, 1, 11)
            data(f["huge"], [(None, 1 << 54), (lcn, 1)], (1 << 63) + self.CS, flags=0x8000)
            data(f["max"], [(None, 1 << 56)], (1 << 64) - 1, flags=0x8000)
        if "comp" in folders:
            f = folder("comp", [("end", 0), ("bad", 0), ("huge", 0)])
            u0, u1, ub = self.take(1), self.take(1), self.take(1)
            c0 = self.lznt1_run_of(ord("A")) * 2
            img[u0 * self.CS:u0 * self.CS + len(c0)] = c0
            c1 = self.lznt1_run_of(ord("B"))
            img[u1 * self.CS:u1 * self.CS + len(c1)] = c1
            data(f["end"], [(u0, 1), (None, 15), (u1, 1), (None, 15)], 8192 + 3000,
                 flags=1, unit=4)
            bad = self.lznt1_run_of(ord("C"), 0x0FFF) + b"\xFF\xBF"
            img[ub * self.CS:ub * self.CS + len(bad)] = bad
            data(f["bad"], [(ub, 1), (None, 15)], 8192, flags=1, unit=4)
            data(f["huge"], [(ub, 1), (None, 255)], 256 * self.CS, flags=1, unit=8)
        if "list" in folders:
            f = folder("list", [("good", 2048), ("twice", 2048), ("far", 2048),
                                ("self", 2048), ("back", 2048)])
            la, lb = self.take(2), self.take(2)
            self.fill(la, 2, 21)
            self.fill(lb, 2, 23)
            pa, pb = next(n), next(n)
            self.record(pa, [self.nonresident(0x80, self.runs([(la, 2)]), 2048, last_vcn=1)])
            self.record(pb, [self.nonresident(0x80, self.runs([(lb, 2)]), 2048, vcn=2,
                                              last_vcn=3)])

            def listed(r, pieces):
                value = b"".join(S.pack("<IHBBQQH6x", 0x80, 0x20, 0, 0x1A, vcn, holder | 1 << 48,
                                        0) for holder, vcn in pieces)
                self.record(r, [self.std(), self.resident(0x20, value)])
            listed(f["good"], [(pa, 0), (pb, 2)])
            listed(f["twice"], [(pa, 0), (pa, 0), (pb, 2)])
            listed(f["far"], [(pa, 0), (0xFFFFFFFFFF, 2)])
            listed(f["self"], [(f["self"], 0)])
            listed(f["back"], [(pb, 2), (pa, 0)])
        if "runs" in folders:
            f = folder("runs", [("zero", 512), ("lcn", 512), ("len", 512), ("neg", 512),
                                ("cut", 512)])
            raw(f["zero"], bytes([0x11, 0x00, 0x40, 0x11, 0x01, 0x01, 0x00]), 512)
            raw(f["lcn"], bytes([0x31, 0x01, 0x00, 0x00, 0x01, 0x00]), 512)
            raw(f["len"], bytes([0x18]) + b"\xFF" * 7 + bytes([0x7F, 0x40, 0x00]), 512)
            raw(f["neg"], bytes([0x11, 0x01, 0x40, 0x11, 0x01, 0x80, 0x00]), 1024)
            raw(f["cut"], bytes([0x88, 0x01]), 512)
        if "rec" in folders:
            f = folder("rec", [(x, 4) for x in ("torn", "count", "alen", "voff", "used",
                                                "free")])
            for r in f.values():
                small(r, b"good")
            second = 0x38 + 0x60
            S.pack_into("<H", img, self.at(f["torn"]) + 1022, 2)
            S.pack_into("<H", img, self.at(f["count"]) + 6, 2)
            S.pack_into("<I", img, self.at(f["alen"]) + second + 4, 0x2000)
            S.pack_into("<H", img, self.at(f["voff"]) + second + 0x14, 0x3F0)
            S.pack_into("<I", img, self.at(f["used"]) + 0x18, 0x2000)
            S.pack_into("<H", img, self.at(f["free"]) + 0x16, 0)
        if "rep" in folders:
            d = next(n)
            root.append(("rep", d, True, 0))
            link, junction, wof = next(n), next(n), next(n)
            self.directory(d, 5, [("link", link, False, 0), ("junc", junction, True, 0),
                                  ("wof", wof, False, 16)])
            target = "\\??\\C:\\Windows".encode("utf-16-le")
            value = S.pack("<IHH", 0xA000000C, 56, 0) + target
            self.record(link, [self.std(), self.resident(0xC0, value + bytes(64 - len(value)))])
            self.directory(junction, d, [], reparse_tag=0xA0000003)
            self.record(wof, [self.std(), self.resident(0xC0, S.pack("<I", 0x80000017)
                                                        + bytes(12)),
                              self.resident(0x80, b"0" * 16)])
        self.directory(5, 5, root)
        return bytes(img)


def ntfs_handmade_seeds(out):
    """The hand-made volume (HandNtfs): all of it, each folder alone (so a
    mutation lands near one kind of damage), and an $MFT whose own
    attribute list loops."""
    everything = HandNtfs().build()
    write(out, "seed-handmade", sparse(everything))
    for folder in ("ok", "big", "comp", "list", "runs", "rec", "rep"):
        write(out, "seed-handmade-" + folder, sparse(HandNtfs().build((folder,))))
    # $MFT in pieces, its list naming record 0's own piece twice: a loop
    # at mount time (load_attr from ntfs_mount).
    h = HandNtfs()
    img = bytearray(h.build(("ok",)))
    mft = h.MFT_RECORDS * h.RS
    value = b"".join(struct.pack("<IHBBQQH6x", 0x80, 0x20, 0, 0x1A, 0, 0 | 1 << 48, 1)
                     for _ in range(2))
    attrs = [h.std(), h.nonresident(0x80, h.runs([(h.MFT_LCN, mft // h.CS)]), mft,
                                     last_vcn=mft // h.CS - 1), h.resident(0x20, value)]
    h.img = img
    h.record(0, attrs)
    write(out, "seed-handmade-mft-list-loop", sparse(bytes(h.img)))


# ---------------------------------------------------------------- ext4 --

def tool(name):
    path = shutil.which(name)
    if path is None:
        for d in ("/usr/sbin", "/sbin"):
            if os.path.exists(os.path.join(d, name)):
                return os.path.join(d, name)
    return path


def ext4_tree(root, entries):
    """A folder for mke2fs -d: nested folders, links of both kinds, a hard
    link, a FIFO, a sparse file and one in many pieces (an extent tree
    deeper than the inode), and a folder big enough for an htree."""
    os.makedirs(os.path.join(root, "a", "b", "c"))
    with open(os.path.join(root, "hello.txt"), "wb") as f:
        f.write(b"Hello from ext4!\n")
    with open(os.path.join(root, "a", "b", "c", "deep.txt"), "wb") as f:
        f.write(b"deep\n" * 300)
    os.link(os.path.join(root, "hello.txt"), os.path.join(root, "again.txt"))
    os.symlink("hello.txt", os.path.join(root, "fast-link"))
    os.symlink("./" * 40 + "a/b/c/deep.txt", os.path.join(root, "slow-link"))
    os.mkfifo(os.path.join(root, "fifo"))
    with open(os.path.join(root, "sparse.bin"), "wb") as f:
        f.write(b"start")
        f.seek(300000)
        f.write(b"end")
    with open(os.path.join(root, "pieces.bin"), "wb") as f:
        for i in range(24):                 # data, hole, data, hole, ...
            f.seek(i * 8192)
            f.write(bytes([i + 1]) * 16)
    os.makedirs(os.path.join(root, "many"))
    for i in range(entries):
        with open(os.path.join(root, "many", "a file named %03d" % i), "wb") as f:
            f.write(b"%d" % i)


def crc32c_raw(crc, data):
    """CRC-32C (Castagnoli, reflected) with no pre- or post-inversion: the
    kernel's crc32c_raw (src/lib/crc32.c), which ext4 and jbd2 use."""
    table = CRC32C_TABLE
    for byte in data:
        crc = table[(crc ^ byte) & 0xFF] ^ (crc >> 8)
    return crc


def _crc32c_table():
    table = []
    for n in range(256):
        c = n
        for _ in range(8):
            c = (c >> 1) ^ 0x82F63B78 if c & 1 else c >> 1
        table.append(c)
    return table


CRC32C_TABLE = _crc32c_table()

JBD2_MAGIC = 0xC03B3998


def ext4_with_journal(image, damage=None, csum=True):
    """`image` (an ext4 volume mke2fs made, 1 KiB blocks, with a journal)
    with committed transactions in its journal and "needs recovery" set:
    what a power cut leaves after Linux committed but before it wrote the
    blocks in place. The transactions log copies of blocks as they are
    (the group descriptors, group 0's block bitmap, the first inode table
    block) - replayed, they change nothing - and a free block that starts
    with the journal's magic (written escaped), revoked again by the
    third. A fourth transaction has no commit block (not replayed).
    damage="target": the second transaction's last block goes past the
    volume's end (the replay must keep the journal and go read-only).
    The replay is ext4_journal.c's; the fuzzer mutates from here."""
    img = bytearray(image)
    sb = 1024
    bs = 1024 << struct.unpack_from("<I", img, sb + 0x18)[0]
    if bs != 1024:
        return None
    blocks_count = struct.unpack_from("<I", img, sb + 0x04)[0]
    first_data = struct.unpack_from("<I", img, sb + 0x14)[0]
    incompat = struct.unpack_from("<I", img, sb + 0x60)[0]
    desc_size = struct.unpack_from("<H", img, sb + 0xFE)[0] if incompat & 0x80 else 32
    # The journal's map, as the superblock keeps a copy (s_jnl_blocks):
    # an extent header, then up to four extents (a small volume's journal
    # is often in pieces, around group 0's tables).
    jnl = sb + 0x10C
    magic, entries, _, depth = struct.unpack_from("<HHHH", img, jnl)
    if img[sb + 0xFD] != 1 or magic != 0xF30A or depth != 0 or entries > 4:
        return None
    extents = []
    for e in range(entries):
        ee_block, ee_len, ee_hi, ee_lo = struct.unpack_from("<IHHI", img, jnl + 12 + 12 * e)
        extents.append((ee_block, ee_len, ee_lo | ee_hi << 32))

    def place(lblk):
        for start, length, physical in extents:
            if start <= lblk < start + length:
                return physical + lblk - start
        raise ValueError("journal block %d not mapped" % lblk)

    jsb = place(0) * bs
    if struct.unpack_from(">I", img, jsb)[0] != JBD2_MAGIC:
        return None
    maxlen, first = struct.unpack_from(">II", img, jsb + 0x10)
    if maxlen < first + 40 or maxlen > sum(length for _, length, _ in extents):
        return None
    uuid = bytes(img[jsb + 0x30:jsb + 0x40])
    seed = crc32c_raw(0xFFFFFFFF, uuid)
    gdt = first_data + 1
    bitmap, = struct.unpack_from("<I", img, gdt * bs)
    itable, = struct.unpack_from("<I", img, gdt * bs + 8)
    free = None
    for bit in range(min(8192, blocks_count - first_data) - 1, 0, -1):
        if not img[bitmap * bs + bit // 8] & (1 << (bit % 8)):
            free = first_data + bit
            break
    if free is None:
        return None

    def block(lblk):
        return place(lblk) * bs

    def seal(b, at):
        if csum:
            c = crc32c_raw(crc32c_raw(crc32c_raw(seed, b[:at]), b"\0\0\0\0"), b[at + 4:])
            struct.pack_into(">I", b, at, c)

    sequence = 1000
    pos = [first]

    def put(b):
        img[block(pos[0]):block(pos[0]) + bs] = b
        pos[0] += 1

    def revoke(seq, revoked):
        b = bytearray(bs)
        struct.pack_into(">III", b, 0, JBD2_MAGIC, 5, seq)
        at = 16
        for r in revoked:
            struct.pack_into(">II", b, at, r >> 32, r & 0xFFFFFFFF)
            at += 8
        struct.pack_into(">I", b, 12, at)
        seal(b, bs - 4)
        put(b)

    def transaction(seq, logged, commit=True):
        d = bytearray(bs)
        struct.pack_into(">III", d, 0, JBD2_MAGIC, 1, seq)
        at, copies = 12, []
        for i, (target, data) in enumerate(logged):
            data = bytearray(data)
            flags = (0x2 if i else 0) | (0x8 if i == len(logged) - 1 else 0)
            if struct.unpack_from(">I", data, 0)[0] == JBD2_MAGIC:
                data[0:4] = b"\0\0\0\0"
                flags |= 0x1
            if csum:
                c = crc32c_raw(crc32c_raw(seed, struct.pack(">I", seq)), data)
                struct.pack_into(">IIII", d, at, target & 0xFFFFFFFF, flags, target >> 32, c)
                at += 16
            else:
                struct.pack_into(">IHHI", d, at, target & 0xFFFFFFFF, 0, flags, target >> 32)
                at += 12
            if i == 0:
                d[at:at + 16] = uuid
                at += 16
            copies.append(data)
        seal(d, bs - 4)
        put(d)
        for c in copies:
            put(c)
        if commit:
            c = bytearray(bs)
            struct.pack_into(">III", c, 0, JBD2_MAGIC, 2, seq)
            struct.pack_into(">QI", c, 0x30, 1700000000 + seq, 0)
            seal(c, 0x10)
            put(c)

    def copy(b):
        return bytes(img[b * bs:(b + 1) * bs])

    magic_block = struct.pack(">I", JBD2_MAGIC) + bytes(range(256)) * 3 + bytes(bs - 4 - 768)
    second_target = blocks_count + 9 if damage == "target" else free
    transaction(sequence, [(gdt, copy(gdt)), (bitmap, copy(bitmap))])
    if damage == "superblock":
        # audit 9, K1000: the log rewrites the superblock with twice the
        # inode size (checksum right); the replay must refuse the new shape.
        # (The superblock already says "needs recovery": set it first.)
        struct.pack_into("<I", img, sb + 0x60, incompat | 0x4)
        sblock = bytearray(copy(1))
        inode_size, = struct.unpack_from("<H", sblock, 0x58)
        struct.pack_into("<H", sblock, 0x58, min(inode_size * 2, bs))
        if struct.unpack_from("<I", sblock, 0x64)[0] & 0x400:
            struct.pack_into("<I", sblock, 0x3FC, crc32c_raw(0xFFFFFFFF, bytes(sblock[:0x3FC])))
        transaction(sequence + 1, [(itable, copy(itable)), (1, bytes(sblock))])
    else:
        transaction(sequence + 1, [(itable, copy(itable)), (second_target, magic_block)])
    revoke(sequence + 2, [free])
    transaction(sequence + 2, [(gdt, copy(gdt))])
    transaction(sequence + 3, [(bitmap, copy(bitmap))], commit=False)
    # The journal's superblock: not empty, from `first`, with the features.
    struct.pack_into(">II", img, jsb + 0x18, sequence, first)
    struct.pack_into(">I", img, jsb + 0x28, 0x01 | 0x02 | (0x10 if csum else 0))
    img[jsb + 0x50] = 4 if csum else 0
    struct.pack_into(">I", img, jsb + 0xFC, 0)
    if csum:
        struct.pack_into(">I", img, jsb + 0xFC, crc32c_raw(0xFFFFFFFF, bytes(img[jsb:jsb + 1024])))
    # "Needs recovery", and the superblock's checksum right again.
    struct.pack_into("<I", img, sb + 0x60, incompat | 0x4)
    if struct.unpack_from("<I", img, sb + 0x64)[0] & 0x400:
        struct.pack_into("<I", img, sb + 0x3FC, crc32c_raw(0xFFFFFFFF, bytes(img[sb:sb + 0x3FC])))
    return bytes(img)


def ext4_seeds(out):
    mke2fs, e2fsck = tool("mke2fs"), tool("e2fsck")
    made = 0
    if mke2fs:
        variants = [
            # name, size, mke2fs options
            ("seed-ext4-1k", 3 << 20, ["-t", "ext4", "-b", "1024", "-O", "orphan_file"]),
            ("seed-ext4-4k", 8 << 20, ["-t", "ext4", "-b", "4096",
                                       "-O", "^has_journal"]),
            ("seed-ext4-2k-inline", 3 << 20, ["-t", "ext4", "-b", "2048",
                                              "-O", "inline_data,^has_journal"]),
            ("seed-ext4-old", 3 << 20, ["-t", "ext4", "-b", "1024",
                                        "-O", "^metadata_csum,^64bit,uninit_bg,^has_journal"]),
            ("seed-ext4-metabg", 3 << 20, ["-t", "ext4", "-b", "1024", "-g", "1024",
                                           "-O", "meta_bg,^resize_inode,^has_journal"]),
            ("seed-ext2", 2 << 20, ["-t", "ext2", "-b", "1024"]),
        ]
        for name, size, options in variants:
            with tempfile.TemporaryDirectory() as tmp:
                tree = os.path.join(tmp, "tree")
                ext4_tree(tree, 150)
                img = os.path.join(tmp, "ext4.img")
                with open(img, "wb") as f:
                    f.truncate(size)
                r = subprocess.run([mke2fs, "-F", "-q", "-N", "256", "-L", "FUZZEXT4",
                                    "-U", "4b6f7661-6c65-6e00-0000-000000000004",
                                    "-E", "root_owner=0:0,hash_seed=4b6f7661-6c65-6e00-0000-0000000000aa",
                                    "-d", tree] + options + [img],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                if r.returncode != 0:
                    continue
                if e2fsck:              # -D: the big folder gets its htree
                    subprocess.run([e2fsck, "-fyD", img], stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL)
                data = open(img, "rb").read()
                write(out, name, sparse(data))
                made += 1
                if name == "seed-ext4-1k":
                    # The journal replayed: committed transactions, with
                    # and without checksums, and one damaged.
                    for suffix, damage, csum in (("", None, True), ("-nocsum", None, False),
                                                 ("-damaged", "target", True),
                                                 ("-superblock", "superblock", True)):
                        crashed = ext4_with_journal(data, damage, csum)
                        if crashed is not None:
                            write(out, "seed-ext4-journal" + suffix, sparse(crashed))
                        else:
                            print("note: no journal seeds (the journal isn't where expected)",
                                  file=sys.stderr)
    if made == 0:
        print("note: no mke2fs; the ext4 fuzzer starts from a bare superblock", file=sys.stderr)
        img = bytearray(2048 * SECTOR)
        sb = 1024
        struct.pack_into("<IIIIIIIIII", img, sb, 128, 1024, 0, 900, 117, 1, 0, 0, 8192, 8192)
        struct.pack_into("<I", img, sb + 0x28, 128)
        struct.pack_into("<HH", img, sb + 0x38, 0xEF53, 1)
        struct.pack_into("<I", img, sb + 0x4C, 1)
        struct.pack_into("<IH", img, sb + 0x54, 11, 128)
        write(out, "seed-superblock", sparse(bytes(img)))


# --------------------------------------------------- partition tables --

def mbr_entry(boot, kind, start, size):
    return struct.pack("<B3sB3sII", boot, b"\x00\x02\x00", kind, b"\xfe\xff\xff", start, size)


GPT_BASIC = bytes.fromhex("A2A0D0EBE5B9334487C068B6B72699C7")
GPT_LINUX = bytes.fromhex("AF3DC60F838472478E793D69D8477DE4")
GPT_EFI = bytes.fromhex("28732AC11FF8D211BA4B00A0C93EC93B")


def gpt_image(sectors, image=None, main_fix=None, backup_fix=None):
    """A disk of `sectors` with a GPT whose backup ends the first `image`
    sectors (the disk's end by default). main_fix / backup_fix change
    header fields (alternate, first, last, entries, guid) before the CRCs
    are made; each array is written where its header says."""
    image = image or sectors
    img = bytearray(sectors * SECTOR)
    mbr = bytearray(SECTOR)
    mbr[446:462] = mbr_entry(0, 0xEE, 1, sectors - 1)
    mbr[510:512] = b"\x55\xAA"
    array = bytearray(128 * 128)
    parts = [(GPT_EFI, 2048, 4095, "EFI system partition"),
             (GPT_BASIC, 4096, 6143, "Basic data"), (GPT_LINUX, 6144, 10239, "Linux"), (GPT_BASIC, 10240, 12287, "")]
    for i, (kind, first, last, name) in enumerate(parts):
        e = bytearray(128)
        e[0:16] = kind
        e[16:32] = bytes([i + 1] * 16)
        struct.pack_into("<QQQ", e, 32, first, last, 1 if i == 0 else 0)
        n = name.encode("utf-16-le")[:72]
        e[56:56 + len(n)] = n
        array[i * 128:(i + 1) * 128] = e
    crc = zlib.crc32(bytes(array)) & 0xFFFFFFFF
    last = image - 1

    def header(me, fields):
        h = bytearray(SECTOR)
        h[0:8] = b"EFI PART"
        struct.pack_into("<IIIIQQQQ16sQIII", h, 8, 0x00010000, 92, 0, 0, me,
                         fields["alternate"], fields["first"], fields["last"], fields["guid"],
                         fields["entries"], 128, 128, crc)
        struct.pack_into("<I", h, 16, zlib.crc32(bytes(h[:92])) & 0xFFFFFFFF)
        return h
    copies = [(1, dict(alternate=last, first=34, last=last - 33, guid=bytes(range(16)),
                       entries=2), main_fix),
              (last, dict(alternate=1, first=34, last=last - 33, guid=bytes(range(16)),
                          entries=last - 32), backup_fix)]
    for me, fields, fix in copies:
        fields.update(fix or {})
        at = fields["entries"] * SECTOR
        img[at:at + len(array)] = array[:max(0, len(img) - at)]
    for me, fields, fix in copies:         # the headers win over a moved array
        img[me * SECTOR:(me + 1) * SECTOR] = header(me, fields)
    img[0:SECTOR] = mbr                    # and the MBR over everything
    return bytes(img)


def ptable_seeds(out):
    sectors = 16384                     # 8 MiB: the most the sparse format holds
    img = bytearray(sectors * SECTOR)
    mbr = bytearray(SECTOR)
    struct.pack_into("<I", mbr, 440, 0xCAFEF00D)
    # A free 1 MiB gap at 12288, so the fuzzer's edits have room.
    entries = [mbr_entry(0x80, 0x0C, 2048, 2048), mbr_entry(0, 0x07, 4096, 2048),
               mbr_entry(0, 0x05, 6144, 6144), mbr_entry(0, 0x83, 14336, 1024)]
    mbr[446:510] = b"".join(entries)
    mbr[510:512] = b"\x55\xAA"
    img[0:SECTOR] = mbr
    # The extended partition: three logical partitions in a chain of EBRs.
    ebr_at = [0, 2048, 4096]
    for i, rel in enumerate(ebr_at):
        e = bytearray(SECTOR)
        e[446:462] = mbr_entry(0, 0x0B, 64, 1024)
        if i + 1 < len(ebr_at):
            e[462:478] = mbr_entry(0, 0x05, ebr_at[i + 1], 2048)
        e[510:512] = b"\x55\xAA"
        o = (6144 + rel) * SECTOR
        img[o:o + SECTOR] = e
    write(out, "seed-mbr", sparse(bytes(img)))

    # GPT: protective MBR, both headers, both arrays.
    write(out, "seed-gpt", sparse(gpt_image(sectors)))
    # One seed per layout rule ptable.c checks (gpt_layout_ok,
    # gpt_copies_agree), each with correct CRCs so only the rule rejects it:
    # the fuzzer starts next to every rejection.
    last = sectors - 1
    broken = {
        # main header naming itself as its backup; backup outside the disk
        # (a truncated image: read only); backup inside the usable space
        "main-self": ({"alternate": 1}, None),
        "main-alt-outside": ({"alternate": sectors}, None),
        "main-alt-in-usable": ({"alternate": 8000}, None),
        # main array in the usable space; usable space over the main array;
        # main array on the protective MBR
        "main-array-in-usable": ({"entries": 40}, None),
        "main-usable-over-array": ({"first": 20}, None),
        "main-array-at-0": ({"entries": 0}, None),
        # backup not pointing back at 1; its array in the usable space; its
        # array after its header (an image, so there is room after it)
        "backup-points-away": (None, {"alternate": 2}),
        "backup-array-in-usable": (None, {"entries": last - 40}),
        # copies that disagree: disk GUID, usable range
        "backup-guid": (None, {"guid": bytes(range(1, 17))}),
        "backup-usable": (None, {"last": last - 100}),
        # both headers naming themselves
        "both-self": ({"alternate": 1}, {"alternate": last}),
    }
    for name, (main_fix, backup_fix) in broken.items():
        write(out, "seed-gpt-" + name, sparse(gpt_image(sectors, main_fix=main_fix,
                                                         backup_fix=backup_fix)))
    image = sectors - 512
    write(out, "seed-gpt-backup-array-after-header",
          sparse(gpt_image(sectors, image=image,
                           backup_fix={"entries": image})))
    # A moved backup (an ISO written to a bigger stick): still editable.
    write(out, "seed-gpt-backup-moved", sparse(gpt_image(sectors, image=image)))
    # An image bigger than the disk (truncated): its backup and part of its
    # usable space past the end; read from the main copy, never written.
    big = gpt_image(sectors + 4096)
    write(out, "seed-gpt-truncated", sparse(big[:sectors * SECTOR]))
    # The same next to a hybrid MBR: not editable.
    img = bytearray(gpt_image(sectors, image=image))
    img[462:478] = mbr_entry(0, 0x0C, 2048, 2048)
    write(out, "seed-gpt-backup-moved-hybrid", sparse(bytes(img)))

    # MBR chains of logical partitions that ptable.c cuts: a logical over
    # its own EBR, a link into the partition before it, a long chain of
    # empty EBRs, two extended partitions, an extended one at sector 0.
    def mbr_disk(primary, ebrs):
        img = bytearray(sectors * SECTOR)
        m = bytearray(SECTOR)
        m[446:446 + 16 * len(primary)] = b"".join(primary)
        m[510:512] = b"\x55\xAA"
        img[0:SECTOR] = m
        for at, first, link in ebrs:
            e = bytearray(SECTOR)
            if first is not None:
                e[446:462] = first
            if link is not None:
                e[462:478] = link
            e[510:512] = b"\x55\xAA"
            img[at * SECTOR:(at + 1) * SECTOR] = e
        return bytes(img)
    ext = mbr_entry(0, 0x0F, 4096, 8192)
    write(out, "seed-mbr-logical-over-ebr",
          sparse(mbr_disk([ext], [(4096, mbr_entry(0, 0x83, 0, 1000), None)])))
    write(out, "seed-mbr-link-into-logical",
          sparse(mbr_disk([ext], [(4096, mbr_entry(0, 0x83, 63, 2000),
                                   mbr_entry(0, 0x05, 1000, 500)),
                                  (5096, mbr_entry(0, 0x83, 63, 100), None)])))
    write(out, "seed-mbr-long-chain",
          sparse(mbr_disk([ext], [(4096 + i, None, mbr_entry(0, 0x05, i + 1, 1))
                                  for i in range(40)])))
    write(out, "seed-mbr-two-extended",
          sparse(mbr_disk([ext, mbr_entry(0, 0x05, 12288, 2048)],
                          [(4096, mbr_entry(0, 0x83, 63, 1000), None),
                           (12288, mbr_entry(0, 0x83, 63, 1000), None)])))
    write(out, "seed-mbr-extended-at-0", sparse(mbr_disk([mbr_entry(0, 0x0F, 0, 8192)], [])))

    # A disk with a file system on it and no table, and an empty one.
    img = bytearray(4096 * SECTOR)
    img[0:3] = b"\xEB\x58\x90"
    img[3:11] = b"MSWIN4.1"
    struct.pack_into("<HBHB", img, 11, SECTOR, 1, 32, 2)
    img[82:90] = b"FAT32   "
    img[510:512] = b"\x55\xAA"
    write(out, "seed-whole", sparse(bytes(img)))


# ----------------------------------------------------------------- HID --

KEYBOARD = bytes([
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00,
    0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01,
    0x75, 0x03, 0x91, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07,
    0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0])
MOUSE = bytes([
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01,
    0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01,
    0x75, 0x03, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81,
    0x25, 0x7F, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06, 0x05, 0x0C, 0x0A, 0x38, 0x02, 0x95,
    0x01, 0x81, 0x06, 0xC0, 0xC0])
# Keyboard with an NKRO bitmap (report 1) and a mouse with 16-bit axes
# (report 2), as gaming keyboards send; push/pop and a long item too.
COMBO = bytes([
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x19, 0x04, 0x29, 0x70,
    0x95, 0x6D, 0x81, 0x02, 0xA4, 0x75, 0x03, 0x95, 0x01, 0x81, 0x01, 0xB4, 0xC0,
    0xFE, 0x02, 0x00, 0xAA, 0xBB,
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, 0x05, 0x09, 0x19, 0x01, 0x29, 0x08,
    0x95, 0x08, 0x75, 0x01, 0x81, 0x02, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01,
    0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06, 0x09, 0x38, 0x15, 0x81,
    0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xC0])


def hid_seeds(out):
    def seed(desc, reports):
        s = struct.pack("<H", len(desc)) + desc
        for r in reports:
            s += bytes([len(r)]) + r
        return s
    write(out, "seed-keyboard", seed(KEYBOARD, [bytes([2, 0, 4, 5, 0, 0, 0, 0]),
                                                 bytes([0, 0, 4, 0, 0, 0, 0, 0]),
                                                 bytes([0, 0, 1, 1, 1, 1, 1, 1]),
                                                 bytes(8)]))
    write(out, "seed-mouse", seed(MOUSE, [bytes([1, 5, 0xFB, 1, 0]), bytes([0, 0, 0, 0xFF, 1])]))
    write(out, "seed-combo", seed(COMBO, [bytes([1, 0x02]) + bytes(14) + b"\x01",
                                          bytes([2, 1, 0x10, 0x00, 0xF0, 0xFF, 1]),
                                          bytes([1]) + bytes(15)]))


# ----------------------------------------------------------------- USB --

def descriptors(*interfaces):
    body = b"".join(interfaces)
    total = 9 + len(body)
    return struct.pack("<BBHBBBBB", 9, 2, total, len(interfaces), 1, 0, 0x80, 50) + body


def interface(number, cls, sub, proto, endpoints, alternate=0, extra=b""):
    return struct.pack("<BBBBBBBBB", 9, 4, number, alternate, len(endpoints), cls, sub,
                       proto, 0) + extra + b"".join(endpoints)


def endpoint(address, attributes, size, interval=0):
    return struct.pack("<BBBBHB", 7, 5, address, attributes, size, interval)


def hid_descriptor(length):
    return struct.pack("<BBHBBBH", 9, 0x21, 0x0111, 0, 1, 0x22, length)


def scsi(outcome, data=b""):
    return struct.pack("<BH", outcome, len(data)) + data


def usb_seeds(out):
    kbd = descriptors(interface(0, 3, 1, 1, [endpoint(0x81, 3, 8, 10)],
                                extra=hid_descriptor(len(KEYBOARD))))
    combo = descriptors(interface(0, 3, 1, 1, [endpoint(0x81, 3, 8, 10)],
                                  extra=hid_descriptor(len(KEYBOARD))),
                        interface(1, 3, 1, 2, [endpoint(0x82, 3, 4, 10)],
                                  extra=hid_descriptor(len(MOUSE))))
    # A disk: bulk-only on alternate setting 0, UAS on setting 1, and
    # SuperSpeed companions after the endpoints.
    companion = struct.pack("<BBBBH", 6, 0x30, 3, 0, 0)
    disk = descriptors(interface(0, 8, 6, 0x50, [endpoint(0x81, 2, 1024) + companion,
                                                 endpoint(0x02, 2, 1024) + companion]),
                       interface(0, 8, 6, 0x62, [endpoint(0x83, 2, 1024),
                                                 endpoint(0x04, 2, 1024)], alternate=1))
    inquiry = bytes([0, 0x80, 6, 2, 31, 0, 0, 0]) + b"FUZZ    " + b"Fuzzed stick    " + b"1.00"
    capacity = struct.pack(">II", 131071, 512)
    sense_ua = bytes([0x70, 0, 6, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x29, 0, 0, 0, 0, 0])
    mode = bytes([3, 0, 0, 0])
    replies = (scsi(0, inquiry) + scsi(1) + scsi(0, sense_ua) + scsi(0) + scsi(0, capacity) +
               scsi(0, mode) + b"".join(scsi(0, b"\x5a" * 512) for _ in range(12)))
    big = struct.pack(">II", 0xFFFFFFFF, 512)
    cap16 = struct.pack(">QI", (1 << 33) - 1, 4096) + bytes(20)
    replies_big = (scsi(0x80, inquiry) + scsi(0) + scsi(0, big) + scsi(0, cap16) +
                   scsi(0, bytes([3, 0, 0x80, 0])) + b"".join(scsi(0, b"\x5a" * 64) for _ in range(8)))
    # Regression: endpoint 0 named as the keyboard's interrupt endpoint
    # (0x80) and as the disk's bulk IN, and one endpoint twice: they mapped
    # to the slot / endpoint 0 contexts and were set up as something else.
    bad = descriptors(interface(0, 3, 1, 1, [endpoint(0x80, 3, 8, 10)],
                                extra=hid_descriptor(len(KEYBOARD))),
                      interface(1, 3, 1, 2, [endpoint(0x81, 3, 4, 10)],
                                extra=hid_descriptor(len(MOUSE))),
                      interface(2, 3, 1, 2, [endpoint(0x81, 3, 4, 10)],
                                extra=hid_descriptor(len(MOUSE))),
                      interface(3, 8, 6, 0x50, [endpoint(0x80, 2, 512), endpoint(0x01, 2, 512),
                                                endpoint(0x02, 2, 512)]))
    write(out, "regress-endpoints", struct.pack("<H", len(bad)) + bad)
    for name, config, script in (("seed-keyboard", kbd, b""), ("seed-combo", combo, b""),
                                 ("seed-disk", disk, replies), ("seed-bigdisk", disk, replies_big)):
        write(out, name, struct.pack("<H", len(config)) + config + script)


# ----------------------------------------------------------------- ELF --

def elf_seeds(out):
    def elf(segments, entry):
        phnum = len(segments)
        header = struct.pack("<4sBBBBB7sHHIQQQIHHHHHH", b"\x7fELF", 2, 1, 1, 0, 0, bytes(7),
                             2, 62, 1, entry, 64, 0, 0, 64, 56, phnum, 64, 0, 0)
        table, data = b"", b""
        offset = 64 + 56 * phnum
        for kind, flags, address, body, memsz in segments:
            table += struct.pack("<IIQQQQQQ", kind, flags, offset + len(data), address, address,
                                 len(body), memsz, 0x1000 if kind == 1 else 4)
            data += body
        return header + table + data
    code = b"\x90" * 16 + b"\xeb\xfe"
    # The Kovalen mark (src/abi/program.h): a PT_NOTE every program needs.
    mark = struct.pack("<III8sI", 8, 4, 1, b"Kovalen\0", 1)
    gnu = struct.pack("<III4sI", 4, 4, 3, b"GNU\0", 0)
    write(out, "seed-two", elf([(1, 5, 0x400000, code, len(code)),
                                (1, 6, 0x401000, b"data" * 8, 0x3000),
                                (4, 4, 0, mark, 0)], 0x400000))
    write(out, "seed-one", elf([(1, 5, 0x400000, code, 0x2000),
                                (4, 4, 0, gnu + mark, 0)], 0x400010))
    write(out, "seed-unmarked", elf([(1, 5, 0x400000, code, 0x2000)], 0x400010))


# ---------------------------------------------------------------- ACPI --
# Input: u32 offset of the RSDP, then "physical memory" from address 0.

def acpi_table(signature, body, revision=1):
    """A table: the 36-byte header (with the checksum fixed) and body."""
    length = 36 + len(body)
    header = bytearray(signature + struct.pack("<IBB", length, revision, 0) +
                       b"LEARN " + b"FUZZTABL" + struct.pack("<III", 1, 0x4c524e53, 1))
    table = header + body
    table[9] = (-sum(table)) & 0xFF
    return bytes(table)


def acpi_memory(extended, gas_pm1, s5_form):
    """RSDP -> RSDT/XSDT -> FACP (-> DSDT with \\_S5_), DMAR, APIC."""
    mem = bytearray(0x3000)
    def put(at, data):
        mem[at:at + len(data)] = data
    # The DSDT: some AML around a \_S5_ package.
    if s5_form == 0:
        s5 = b"\x08\\_S5_\x12\x08\x04\x0A\x05\x0A\x05\x00\x00"
    elif s5_form == 1:
        s5 = b"\x08_S5_\x12\x06\x02\x0B\x07\x00\x01"
    else:
        s5 = b"\x08_S5_\x12\x4A\x01\x04\x05\x05"   # two-byte PkgLength, raw values
    dsdt = acpi_table(b"DSDT", b"\x10\x05\\_SB_" + bytes(16) + s5 + bytes(8), 2)
    put(0x1000, dsdt)
    # The FADT: DSDT, SMI port, PM1a/PM1b control, PM timer, flags, reset.
    fadt = bytearray(244 if extended else 116)
    struct.pack_into("<I", fadt, 40 - 36, 0x1000)       # DSDT
    struct.pack_into("<I", fadt, 48 - 36, 0xB2)         # SMI_CMD
    fadt[52 - 36] = 0xF0                                # ACPI_ENABLE
    if not gas_pm1:
        struct.pack_into("<I", fadt, 64 - 36, 0x604)    # PM1a_CNT_BLK
    struct.pack_into("<I", fadt, 76 - 36, 0x608)        # PM_TMR_BLK
    struct.pack_into("<I", fadt, 112 - 36, (1 << 8) | (1 << 10))
    if extended:
        fadt[116 - 36] = 1                              # RESET_REG: I/O
        struct.pack_into("<Q", fadt, 120 - 36, 0xCF9)
        fadt[128 - 36] = 6
        struct.pack_into("<Q", fadt, 140 - 36, 0x1000)  # X_DSDT
        if gas_pm1:
            fadt[172 - 36] = 1                          # X_PM1a_CNT_BLK: I/O
            struct.pack_into("<Q", fadt, 176 - 36, 0x604)
            fadt[184 - 36] = 1                          # X_PM1b_CNT_BLK: I/O
            struct.pack_into("<Q", fadt, 188 - 36, 0x605)
        fadt[208 - 36] = 1                              # X_PM_TMR_BLK: I/O
        struct.pack_into("<Q", fadt, 212 - 36, 0x608)
    put(0x800, acpi_table(b"FACP", bytes(fadt), 5 if extended else 1))
    put(0x700, acpi_table(b"DMAR", bytes([39, 1]) + bytes(10) + bytes([1, 0, 16, 0, 0, 0, 0, 0]) +
                          struct.pack("<Q", 0xFED90000)))
    put(0x600, acpi_table(b"APIC", struct.pack("<II", 0xFEE00000, 1)))
    tables = [0x800, 0x700, 0x600]
    put(0x200, acpi_table(b"RSDT", b"".join(struct.pack("<I", t) for t in tables)))
    put(0x300, acpi_table(b"XSDT", b"".join(struct.pack("<Q", t) for t in tables)))
    rsdp = bytearray(b"RSD PTR " + bytes(1) + b"LEARN " + bytes([2 if extended else 0]) +
                     struct.pack("<I", 0x200) + struct.pack("<I", 36) +
                     struct.pack("<Q", 0x300 if extended else 0) + bytes(4))
    rsdp[8] = (-sum(rsdp[:20])) & 0xFF
    rsdp[32] = (-sum(rsdp[:36])) & 0xFF
    put(0x100, rsdp)
    return struct.pack("<I", 0x100) + bytes(mem)


def acpi_seeds(out):
    write(out, "seed-acpi1", acpi_memory(False, False, 0))
    write(out, "seed-acpi2", acpi_memory(True, False, 1))
    write(out, "seed-acpi2-gas", acpi_memory(True, True, 2))


# ----------------------------------------------------------- line editor --
# Input: u8 capacity selector (capacity = 8 + 4 * it), then the keys.

def line_edit_seeds(out):
    LEFT, UP, HOME, DEL = b"\x1b[D", b"\x1b[A", b"\x1b[H", b"\x1b[3~"
    write(out, "seed-typing", bytes([62]) + b"echo hello" + LEFT * 3 + b"X" + HOME +
          DEL + b"\n" + UP + b"\x15ls -l\n")
    write(out, "seed-tab", bytes([62]) + b"e\t\tc\t\ncat do\t\t\x0cmy\t\n" +
          b"cat \"my f\t\n")
    write(out, "seed-search", bytes([62]) + b"first\nsecond\n\x12sec\x12\x12\x07" +
          b"\x12fir\n")
    write(out, "seed-utf8", bytes([3]) + "caf\u00e9 \u20ac\u4e2d".encode() + LEFT * 2 +
          b"\x7f\x17\x0b\x04")
    write(out, "seed-long-word", bytes([255]) + b"x " + b"a" * 400 + b"\t\t\n")


# ---------------------------------------------------------------- SMBIOS --
# Input: u8 mode (even: an entry point, odd: a structure table), u16
# max_structures, then the bytes.

def smbios_structure(kind, fields, strings):
    body = bytes([kind, 4 + len(fields), 0, 0]) + bytes(fields)
    text = b"".join(s.encode() + b"\0" for s in strings)
    return body + (text if text else b"\0") + b"\0"


def smbios_fields(length, values):
    fields = bytearray(length - 4)
    for offset, value in values.items():
        if isinstance(value, bytes):
            fields[offset - 4:offset - 4 + len(value)] = value
        else:
            fields[offset - 4] = value
    return fields


def smbios_laptop():
    t = smbios_structure(0, smbios_fields(0x1A, {4: 1, 5: 2, 8: 3, 9: 0xFF,
                                                 0x14: 1, 0x15: 47, 0x16: 1, 0x17: 40,
                                                 0x18: struct.pack("<H", 32)}),
                         ["LENOVO", "FSCN30WW", "03/15/2021"])
    t += smbios_structure(1, smbios_fields(0x1B, {4: 1, 5: 2, 6: 3, 7: 4,
                                                  8: bytes(range(16)), 0x19: 5, 0x1A: 6}),
                          ["LENOVO", "82JW", "Legion 5 15IMH6", "SERIAL", "SKU", "Legion"])
    t += smbios_structure(2, smbios_fields(8, {4: 1, 5: 2, 6: 3, 7: 4}),
                          ["LENOVO", "LNVNB161216", "SDK0R32862 WIN", "BOARD"])
    t += smbios_structure(3, smbios_fields(9, {4: 1, 5: 0x0A, 7: 2}), ["LENOVO", "CHASSIS"])
    t += smbios_structure(4, smbios_fields(0x28, {4: 1, 7: 2, 0x10: 3,
                                                  0x12: struct.pack("<HHH", 100, 5040, 2600),
                                                  0x23: 6, 0x24: 6, 0x25: 12}),
                          ["U3E1", "Intel(R) Corporation", "Intel(R) Core(TM) i7-10750H"])
    for slot, size in ((0, 16384), (1, 0x7FFF)):
        t += smbios_structure(17, smbios_fields(0x28, {
            8: struct.pack("<HHH", 64, 64, size), 0x0E: 0x0D, 0x10: 1, 0x11: 2, 0x12: 0x1A,
            0x15: struct.pack("<H", 3200), 0x17: 3, 0x18: 4, 0x1A: 5,
            0x1C: struct.pack("<I", 32768), 0x20: struct.pack("<HHHH", 2933, 1200, 1200, 1200)}),
            ["DIMM %d" % slot, "BANK 0", "Samsung", "SER", "M471A2K43DB1-CWE"])
    t += smbios_structure(22, smbios_fields(0x1A, {4: 1, 5: 2, 8: 3, 9: 2, 0x0A: struct.pack("<HH", 8000, 15360),
                                                   0x14: 4, 0x15: 10}),
                          ["Front", "SMP", "L20M4PC1", "LiP"])
    t += smbios_structure(127, b"", [])
    return t


def smbios_entry64(length, address):
    e = bytearray(24)
    e[0:5] = b"_SM3_"
    e[6], e[7], e[8], e[10] = 24, 3, 2, 1
    struct.pack_into("<IQ", e, 12, length, address)
    e[5] = (-sum(e)) & 0xFF
    return bytes(e)


def smbios_entry32(length, address, count):
    e = bytearray(31)
    e[0:4] = b"_SM_"
    e[5], e[6], e[7] = 31, 2, 8
    e[16:21] = b"_DMI_"
    struct.pack_into("<HIH", e, 22, length, address, count)
    e[21] = (-sum(e[16:31])) & 0xFF
    e[4] = (-sum(e)) & 0xFF
    return bytes(e)


def smbios_seeds(out):
    table = smbios_laptop()
    write(out, "seed-laptop", bytes([1, 0, 0]) + table)
    write(out, "seed-limited", bytes([1, 3, 0]) + table)
    write(out, "seed-entry64", bytes([0, 0, 0]) + smbios_entry64(len(table), 0x7A000000))
    write(out, "seed-entry32", bytes([2, 0, 0]) + smbios_entry32(len(table), 0xF0000, 10))


# ----------------------------------------------------- encrypted volumes --

# The header of block/crypt.c, built the way crypt_create and
# crypt_slot_set build it (the same KDF, wrapping and checks), so a
# seed opens with its password and the fuzzer starts from headers that
# pass every check. fuzz_crypt.c's input: a control byte (bit 0 / 1:
# re-seal copy A / B after mutation, bits 2-3: the disk's size, bit 5:
# open it with the password, bit 4: crypt_check too), then the two 4 KiB
# copies. Most seeds go without bit 5 (the field checks only: thousands
# of inputs a second); two with it (a PBKDF2 run per input that passes
# them: the open, the repair of a torn copy, a slot change).
CRYPT_FUZZ_PASSWORD = b"fuzz"
CRYPT_MIN_ITER = 1000


def crypt_slot(volume_id, index, kind, name, password, key, salt, iterations):
    import hashlib
    import hmac
    tag = hashlib.sha256(salt + name).digest()[:16]
    kek = hashlib.pbkdf2_hmac("sha256", password, salt, iterations, 32)
    pad = hmac.new(kek, b"wrap 1", "sha256").digest() + hmac.new(kek, b"wrap 2", "sha256").digest()
    mac_key = hmac.new(kek, b"check", "sha256").digest()
    wrapped = bytes(a ^ b for a, b in zip(key, pad))
    bound = volume_id + struct.pack("<III", index, kind, iterations) + tag + salt + wrapped
    check = hmac.new(mac_key, bound, "sha256").digest()
    kdf = b"pbkdf2-sha256".ljust(16, b"\0")
    out = struct.pack("<II", kind, iterations) + kdf + tag + salt + wrapped + check + bytes(24)
    assert len(out) == 192
    return out


def crypt_header(sequence, data_sectors, flags, slots, key, volume_id):
    import hashlib
    import hmac
    key_check = hmac.new(key, b"Kovalen volume key" + volume_id, "sha256").digest()
    h = bytearray(4096)
    struct.pack_into("<8sIIQ24sIIQQ16s32sII", h, 0, b"KOVCRYPT", 1, 4096, sequence,
                     b"aes-256-xts-plain64", 512, flags, 2048, data_sectors, volume_id,
                     key_check, 16, 0)
    for i, slot in enumerate(slots):
        h[128 + i * 192:128 + (i + 1) * 192] = slot
    h[4064:4096] = hashlib.sha256(bytes(h[:4064])).digest()
    return bytes(h)


def crypt_seeds(out):
    key = bytes((i * 37 + 11) & 0xFF for i in range(64))
    volume_id = bytes(range(16))
    data = 8192                         # CRYPT_MIN_SECTORS - 2048: size 0 below
    root = crypt_slot(volume_id, 0, 1, b"root", CRYPT_FUZZ_PASSWORD, key, bytes([1]) * 32,
                      CRYPT_MIN_ITER)
    alice = crypt_slot(volume_id, 1, 1, b"alice", b"other", key, bytes([2]) * 32, 1200)
    recovery = crypt_slot(volume_id, 2, 2, b"\x01recovery", b"A" * 32, key, bytes([3]) * 32,
                          CRYPT_MIN_ITER)
    one = crypt_header(1, data, 0, [root], key, volume_id)
    ready = crypt_header(4, data, 1, [root, alice, recovery], key, volume_id)
    older = crypt_header(3, data, 1, [root, alice], key, volume_id)
    last = crypt_header(0xFFFFFFFFFFFFFFFF, data, 1, [root, alice, recovery], key, volume_id)
    seeds = {
        "new": bytes([0]) + one + one,
        "ready": bytes([3 | 16]) + ready + ready,
        "torn": bytes([0]) + ready + older,             # B older: repaired
        "b-only": bytes([2]) + bytes(4096) + ready,
        "bigger-disk": bytes([3 | 4]) + ready + ready,
        # The sequence number at its end: opens, takes no change (-ERANGE).
        "last-sequence": bytes([3 | 16 | 32]) + last + last,
        "last-sequence-torn": bytes([3 | 32]) + last + older,
    }
    for name, seed in seeds.items():
        write(out, "seed-" + name, seed)
        if name in ("ready", "torn"):
            write(out, "seed-" + name + "-open", bytes([seed[0] | 32]) + seed[1:])


def power_seeds(out):
    """The power kit's model (fuzz_power.c): a PCI Express endpoint's
    configuration space with PM and PCIe capabilities, a battery
    discharging for a few minutes, a RAPL register that wraps, numbers."""
    os.makedirs(out, exist_ok=True)
    cfg = bytearray(256)
    struct.pack_into("<I", cfg, 0, 0x15B78086)            # vendor, device
    struct.pack_into("<I", cfg, 4, (1 << 20) | 0x6)        # capability list
    cfg[0x34] = 0x40
    struct.pack_into("<I", cfg, 0x40, 0x01 | (0x50 << 8) | ((1 << 9) << 16))
    struct.pack_into("<I", cfg, 0x44, 0x0)                 # D0
    struct.pack_into("<I", cfg, 0x50, 0x10 | (0x00 << 8) | (4 << 20))   # root port
    struct.pack_into("<I", cfg, 0x5C, 0x3 | (4 << 4) | (3 << 10) | (1 << 18) | (1 << 20))
    struct.pack_into("<I", cfg, 0x60, 0x2 | ((0x3 | (4 << 4) | (1 << 13)) << 16))
    write(out, "seed-config", bytes([0]) + bytes(cfg))
    loop = bytearray(cfg)
    loop[0x51] = 0x40                                       # PCIe -> PM -> PCIe ...
    write(out, "seed-config-loop", bytes([0]) + bytes(loop))
    bat = b""
    left = 60000
    for i in range(12):
        rate = 9000 + (i * 1700) % 7000
        left -= rate * 5 // 3600
        bat += bytes([1 | 2]) + struct.pack("<II", rate, left) + (5000 // 7).to_bytes(3, "little")
    bat += bytes([1]) + struct.pack("<II", 30000, left) + (5000 // 7).to_bytes(3, "little")
    write(out, "seed-battery", bytes([1]) + bat)
    rapl = b""
    raw = 0xFFFF0000
    for i in range(16):
        raw = (raw + 0x3000) & 0xFFFFFFFF
        rapl += struct.pack("<IH", raw, 1000)
    write(out, "seed-rapl", bytes([2]) + rapl)
    write(out, "seed-numbers", bytes([3]) + struct.pack("<QQQ", 1000000, 250, 1000) + bytes([14]))


# ------------------------------------------------ NVMe and SATA identify --

def nvme_seeds(out):
    """fuzz_nvme.c: u8 selector (0 controller, 1 namespace, 2 SMART),
    u32 max latency (us), then the page."""
    ctrl = bytearray(4096)
    struct.pack_into("<HH", ctrl, 0, 0x144D, 0x144D)
    ctrl[4:24] = b"S4EWNX0R123456      "
    ctrl[24:64] = b"Samsung SSD 980 1TB".ljust(40)
    ctrl[64:72] = b"1B4QFXO7"
    ctrl[77] = 9                                   # MDTS
    ctrl[263] = 4                                  # NPSS: five states
    ctrl[265] = 1                                  # APSTA
    struct.pack_into("<HH", ctrl, 266, 357, 358)   # WCTEMP, CCTEMP
    states = [(800, 0, 0, 0), (630, 0, 0, 0), (520, 0, 0, 0),
              (7, 3, 1200, 1200), (5, 3, 2000, 8000)]
    for i, (power, flags, entry, exit_) in enumerate(states):
        struct.pack_into("<HxBII", ctrl, 2048 + 32 * i, power, flags, entry, exit_)
    limit = struct.pack("<I", 100000)
    write(out, "seed-controller", bytes([0]) + limit + bytes(ctrl))
    plain = bytearray(ctrl)
    plain[263] = 0
    plain[265] = 0
    write(out, "seed-controller-no-apst", bytes([3]) + limit + bytes(plain))
    ns = bytearray(4096)
    struct.pack_into("<QQQ", ns, 0, 1953525168, 1953525168, 1953525168)
    ns[25] = 1                                     # NLBAF: two formats
    ns[26] = 0
    struct.pack_into("<I", ns, 128, 9 << 16)
    struct.pack_into("<I", ns, 132, 12 << 16 | 1 << 24)
    write(out, "seed-namespace", bytes([1]) + limit + bytes(ns))
    ns4k = bytearray(ns)
    ns4k[26] = 1
    write(out, "seed-namespace-4k", bytes([4]) + limit + bytes(ns4k))
    smart = bytearray(512)
    smart[0] = 0
    struct.pack_into("<HBBB", smart, 1, 310, 100, 10, 3)
    for i, value in enumerate((123456, 654321, 1000, 2000, 50, 300, 4000, 12, 0, 7)):
        struct.pack_into("<QQ", smart, 32 + 16 * i, value, 0)
    write(out, "seed-smart", bytes([2]) + limit + bytes(smart))


def ahci_seeds(out):
    """fuzz_ahci.c: the 512 bytes of IDENTIFY DEVICE (256 words)."""
    def swapped(text, words):
        raw = text.ljust(words * 2)[:words * 2]
        return b"".join(bytes([raw[i + 1], raw[i]]) for i in range(0, len(raw), 2))
    ident = bytearray(512)
    ident[20:40] = swapped(b"WD-WCC4N1234567", 10)
    ident[54:94] = swapped(b"WDC WD10EZEX-08WN4A0", 20)
    struct.pack_into("<H", ident, 83 * 2, 1 << 10 | 1 << 14)
    struct.pack_into("<Q", ident, 100 * 2, 1953525168)
    struct.pack_into("<H", ident, 106 * 2, 0x4000 | 1 << 13)
    write(out, "seed-disk", bytes(ident))
    big = bytearray(ident)
    struct.pack_into("<H", big, 106 * 2, 0x4000 | 1 << 12)
    write(out, "seed-4k-sectors", bytes(big))
    huge = bytearray(ident)
    struct.pack_into("<Q", huge, 100 * 2, (1 << 64) - 1)
    write(out, "seed-huge", bytes(huge))


def main():
    if len(sys.argv) != 2:
        print("usage: make_seeds.py OUTPUT_DIR", file=sys.stderr)
        return 2
    out = sys.argv[1]
    fat_seeds(os.path.join(out, "fat"))
    exfat_seeds(os.path.join(out, "exfat"))
    ntfs_seeds(os.path.join(out, "ntfs"))
    ext4_seeds(os.path.join(out, "ext4"))
    ptable_seeds(os.path.join(out, "ptable"))
    crypt_seeds(os.path.join(out, "crypt"))
    hid_seeds(os.path.join(out, "hid"))
    usb_seeds(os.path.join(out, "usb"))
    elf_seeds(os.path.join(out, "elf"))
    acpi_seeds(os.path.join(out, "acpi"))
    line_edit_seeds(os.path.join(out, "line_edit"))
    smbios_seeds(os.path.join(out, "smbios"))
    power_seeds(os.path.join(out, "power"))
    nvme_seeds(os.path.join(out, "nvme"))
    ahci_seeds(os.path.join(out, "ahci"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
