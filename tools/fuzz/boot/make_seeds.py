#!/usr/bin/env python3
"""make_seeds.py - seed inputs for the boot fuzzers (tools/fuzz/boot).

    make_seeds.py OUT_DIR

writes OUT_DIR/list/* (lists of hashes, b2sum's format, as the build
writes /boot/limine/hashes.b2 - well formed ones and each kind of damage
boot_policy.c refuses) and OUT_DIR/path/* (four little-endian 64-bit
numbers - a file's address and size, the direct map's offset, a region's
base - then a path, canonical or not) and OUT_DIR/seed/* (the saved random
seed's file and ledger, whole and damaged). Generated, never kept in git.
"""
import hashlib
import os
import struct
import sys
import zlib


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


def seed_file(origin: int, flags: int, generation: int, machine: bytes, fill: int) -> bytes:
    """A saved random seed's file as src/lib/random_seed_file.c writes it."""
    body = b"KVRSEED\0" + struct.pack("<IIIIQ", 1, origin, flags, 0, generation)
    body += machine.ljust(32, b"\0")[:32] + bytes([fill ^ 0x5A]) * 16 + bytes([fill]) * 64
    check = hashlib.blake2b(b"Kovalen random seed v1\0" + body).digest()[:32]
    return body + check


def ledger_file(consumed: int) -> bytes:
    body = b"KVRSUSED" + struct.pack("<IIQ", 1, 0, consumed)
    check = hashlib.blake2b(b"Kovalen random seed ledger v1\0" + body).digest()[:32]
    return body + check


def seeds(out: str) -> None:
    d = os.path.join(out, "seed")
    good = seed_file(3, 1, 5, b"machine", 0xA1)
    write(d, "shutdown", good)
    write(d, "periodic", seed_file(2, 1, 9, b"machine", 0x10))
    write(d, "boot", seed_file(1, 0, 1, b"", 0x00))
    write(d, "ledger", ledger_file(4))
    write(d, "ledger-zero", ledger_file(0))
    write(d, "torn", good[:90])
    write(d, "longer", good + b"\0")
    flipped = bytearray(good)
    flipped[100] ^= 1
    write(d, "flipped", bytes(flipped))
    write(d, "bad-origin", seed_file(7, 1, 5, b"machine", 0xA1))
    write(d, "bad-flags", seed_file(3, 0xFF, 5, b"machine", 0xA1))
    write(d, "generation-0", seed_file(3, 1, 0, b"machine", 0xA1))
    write(d, "empty", b"")


def shutdown_record(state: int, action: int, phase: int, flags: int, busy: int,
                    asked: bytes, waiting: bytes, unwritten: bytes) -> bytes:
    """The shutdown record as src/lib/shutdown_record.c writes it (K1105)."""
    body = b"KVSHUTR\0" + struct.pack("<IIIIIIQQ", 1, state, action, phase, flags, busy,
                                      123456, 789)
    body += asked.ljust(48, b"\0")[:48] + waiting.ljust(48, b"\0")[:48]
    body += unwritten.ljust(44, b"\0")[:44]
    return body + struct.pack("<I", zlib.crc32(body))


def shutrecs(out: str) -> None:
    d = os.path.join(out, "shutrec")
    done = shutdown_record(4, 1, 5, 0, 0, b"initk", b"", b"")
    write(d, "done", done)
    write(d, "running", shutdown_record(1, 0, 0, 0, 0, b"", b"", b""))
    write(d, "saving", shutdown_record(2, 2, 3, 1, 0, b"the power policy",
                                       b"the disk manager's job", b""))
    write(d, "cut", shutdown_record(3, 1, 3, 0, 0, b"initk", b"fsck repair", b""))
    write(d, "unwritten", shutdown_record(4, 1, 5, 6, 2, b"initk", b"", b"usb0 sata1"))
    write(d, "torn", done[:100])
    write(d, "longer", done + b"\0")
    flipped = bytearray(done)
    flipped[60] ^= 1
    write(d, "flipped", bytes(flipped))
    write(d, "bad-state", shutdown_record(9, 1, 5, 0, 0, b"initk", b"", b""))
    write(d, "bad-phase", shutdown_record(4, 1, 9, 0, 0, b"initk", b"", b""))
    write(d, "running-with-action", shutdown_record(1, 1, 0, 0, 0, b"", b"", b""))
    write(d, "empty", b"")


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit("usage: make_seeds.py OUT_DIR")
    lists(sys.argv[1])
    paths(sys.argv[1])
    seeds(sys.argv[1])
    shutrecs(sys.argv[1])


if __name__ == "__main__":
    main()
