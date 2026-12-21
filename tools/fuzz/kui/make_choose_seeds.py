#!/usr/bin/env python3
"""
make_choose_seeds.py - starting inputs for fuzz-kui-choose
(fuzz_kui_choose.c): a path sent whole in two pieces and checked, pieces
out of bounds, and good and bad WM_CHOOSE requests.

Usage: make_choose_seeds.py FOLDER

The layouts are wm/protocol.h's (checked there by _Static_assert):
wm_path_piece = header(8) request(4) offset(2) length(2) bytes;
wm_choose = header(8) request(4) mode(1) reserved(3) path_length(4)
name(96) types(64).
"""
import os
import struct
import sys

PIECE = 232


def record(kind, data):
    return bytes([kind]) + struct.pack("<H", len(data)) + data


def piece(offset, data, length=None):
    length = len(data) if length is None else length
    return record(0, struct.pack("<IIIHH", 127, 0, 1, offset, length) + data)


def whole(length):
    return record(1, struct.pack("<I", length))


def choose(mode, name, types, reserved=b"\0\0\0"):
    body = struct.pack("<IIIB", 26, 0, 1, mode) + reserved + struct.pack("<I", 0)
    body += name.ljust(96, b"\0")[:96] + types.ljust(64, b"\0")[:64]
    return record(2, body)


def main():
    folder = sys.argv[1]
    os.makedirs(folder, exist_ok=True)
    long_path = b"/" + b"a" * 300
    seeds = {
        "two-pieces": piece(0, long_path[:PIECE]) + piece(PIECE, long_path[PIECE:250])
                      + whole(250),
        "short": piece(0, b"/tmp/a.txt") + whole(10) + record(3, b"") + whole(10),
        "gap": piece(0, b"/tmp") + piece(8, b"x") + whole(9),
        "past-end": piece(250, b"abcdef") + piece(0, b"/x", 300),
        "cut-short": piece(0, b"/tmp/abc", 200) + whole(8),
        "relative": piece(0, b"tmp/a") + whole(5),
        "requests": choose(1, b"", b"") + choose(2, b"Report.txt", b"txt md")
                    + choose(3, b"..", b"") + choose(2, b"a/b", b"txt")
                    + choose(1, b"", b"txt  md") + choose(4, b"", b"")
                    + choose(1, b"", b"", b"\0\1\0") + choose(2, b"x" * 96, b""),
    }
    for name, data in seeds.items():
        with open(os.path.join(folder, name), "wb") as f:
            f.write(data)


if __name__ == "__main__":
    main()
