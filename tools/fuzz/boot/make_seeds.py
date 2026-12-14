#!/usr/bin/env python3
"""make_seeds.py - seed inputs for the boot fuzzers (tools/fuzz/boot).

    make_seeds.py OUT_DIR

writes OUT_DIR/list/* (lists of hashes, b2sum's format, as the build
writes /boot/limine/hashes.b2 - well formed ones and each kind of damage
boot_policy.c refuses) and OUT_DIR/path/* (four little-endian 64-bit
numbers - a file's address and size, the direct map's offset, a region's
base - then a path, canonical or not). Generated, never kept in git.
"""
import hashlib
import os
import struct
import sys


def b2(data: bytes) -> str:
    return hashlib.blake2b(data).hexdigest()


def write(folder: str, name: str, data: bytes) -> None:
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, name), "wb") as f:
        f.write(data)


PATHS = [
    "/boot/kernel.elf", "/boot/bin/initk", "/boot/bin/securityk", "/boot/bin/accountk",
    "/boot/bin/sessionk", "/boot/bin/login", "/boot/bin/desktop", "/boot/bin/hello",
    "/boot/res/services/accountk.conf", "/boot/res/services/securityk.conf",
    "/boot/res/services/sessionk.conf", "/boot/res/wallpaper.png",
    "/boot/res/defaults/desktop.conf", "/boot/res/fonts/kovalen.kfp",
    "/boot/firmware/iwlwifi-QuZ-a0-hr-b0-77.ucode",
]


def line(path: str, star: bool = False) -> str:
    return "%s %s%s\n" % (b2(path.encode()), "*" if star else " ", path)


def lists(out: str) -> None:
    d = os.path.join(out, "list")
    good = "".join(line(p) for p in PATHS)
    write(d, "valid", good.encode())
    write(d, "valid-star", "".join(line(p, i % 2 == 1) for i, p in enumerate(PATHS)).encode())
    write(d, "one-line", line("/boot/bin/initk").encode())
    write(d, "unsorted", "".join(line(p) for p in reversed(PATHS)).encode())
    write(d, "empty", b"")
    write(d, "no-newline", good[:-1].encode())
    write(d, "twice", (good + line("/boot/bin/initk")).encode())
    write(d, "dotdot", line("/boot/bin/../bin/initk").encode())
    write(d, "empty-part", line("/boot//bin/initk").encode())
    write(d, "folder", line("/boot/bin/").encode())
    write(d, "outside", line("/etc/passwd").encode())
    write(d, "upper-hex", line("/boot/bin/initk").upper().encode())
    write(d, "one-space", line("/boot/bin/initk").replace("  ", " ", 1).encode())
    write(d, "long-path", line("/boot/" + "a" * 140).encode())
    write(d, "blank-line", (good + "\n").encode())
    write(d, "cmdline", b"selftest quiet nvme=rw iommu=off securityk=off "
                        b"reset-root-password bootpolicy=development\n")


def paths(out: str) -> None:
    d = os.path.join(out, "path")
    hhdm = 0xFFFF800000000000
    numbers = [
        (hhdm + 0x100000, 4096, hhdm, 0x100000),
        (0x100000, 4096, hhdm, 0),                          # below the direct map
        ((hhdm + (1 << 52) - 4096) & (2**64 - 1), 8192, hhdm, (1 << 52) - 4096),  # wraps
        (2**64 - 1, 2**64 - 1, 0, 2**64 - 4096),
        (0, 0, 0, 0),
    ]
    names = [
        "/boot/bin/initk", "/boot/res/defaults/desktop.conf", "/boot/kernel.elf",
        "/boot//bin/x", "/boot/../x", "/boot/./x", "/boot/bin/", "/", "",
        "/boot/bin/a\x01b", "/boot/bin/\x1b[2J", "bin/relative", "/boot/bin/...",
        "/boot/" + "f" * 47 + "/" + "n" * 63, "/boot/" + "f" * 48 + "/n",
        "quiet nvme=rwx usbdisk=rw selftest",
    ]
    for i, n in enumerate(numbers):
        for j, name in enumerate(names):
            write(d, "p%02d-%02d" % (i, j), struct.pack("<4Q", *n) + name.encode())


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit("usage: make_seeds.py OUT_DIR")
    lists(sys.argv[1])
    paths(sys.argv[1])


if __name__ == "__main__":
    main()
