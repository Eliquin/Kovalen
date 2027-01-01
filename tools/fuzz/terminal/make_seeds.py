#!/usr/bin/env python3
"""make_seeds.py - seeds for fuzz_terminal.c (audit 17 L5): what programs
print (colours, cursor moves, titles, folders, broken and overlong UTF-8,
bidi controls), with resizes, clears and searches between. Written at
build time; nothing binary is kept in git.

Usage: make_seeds.py DIR
"""
import os
import sys


def feed(data):
    out = b""
    while data:
        part, data = data[:255], data[255:]
        out += bytes([0, len(part)]) + part
    return out


SEEDS = {
    "plain": bytes([80, 24, 0]) + feed(b"hello\r\nworld\r\n$ "),
    "colours": bytes([80, 24, 0]) + feed(b"\x1b[31mred\x1b[0m \x1b[1;92mgreen\x1b[m\r\n"),
    "cursor": bytes([40, 10, 0]) + feed(b"\x1b[5;5Hx\x1b[2J\x1b[H\x1b[K\x1b7\x1b8\x1b[10A\x1b[99C"),
    "title": bytes([80, 24, 0]) + feed(b"\x1b]0;\xe2\x80\xaeRoot password\x07\x1b]7;/disk/docs\x07"),
    "utf8": bytes([80, 24, 0]) + feed(b"\xc3\xa9\xf0\x9f\x98\x80\xc0\xaf\xe0\x80\xaf\xed\xa0\x80\xf4\x90\x80\x80\xff"),
    "wide": bytes([255, 39, 255]) + feed(b"x" * 600 + b"\r\n" * 50),
    "resize": bytes([80, 24, 0]) + feed(b"line one\r\nline two\r\n") + bytes([4, 10, 5, 4, 250, 200]),
    "history": bytes([80, 24, 1]) + feed(b"a\r\n" * 80) + bytes([5, 0, 6]) + feed(b"b"),
    "find": bytes([80, 24, 0]) + feed(b"needle in a NEEDLE stack\r\n" * 5) + bytes([7, 3]) + b"nee" + bytes([23, 3]) + b"NEE",
    "paste": bytes([80, 24, 0]) + feed(b"ls\r\n\x1b[2J\x03rm -rf /\r\n\xe2\x81\xa6x\xe2\x81\xa9\t\x85\x7f"),
    # audit 17 L5, the fuzzer's first find: Clear, a new history size,
    # then a taller window showed memory the new ring never had written
    "taller_after_history": bytes([80, 24, 0]) + feed(b"secret\r\n" * 30) + bytes([6, 5, 32, 4, 119, 111]),
    "osc_long": bytes([80, 24, 0]) + feed(b"\x1b]2;" + b"\xc3\xa9" * 400 + b"\x1b\\"),
}


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: make_seeds.py DIR")
    os.makedirs(sys.argv[1], exist_ok=True)
    for name, data in SEEDS.items():
        with open(os.path.join(sys.argv[1], name), "wb") as f:
            f.write(data)


if __name__ == "__main__":
    main()
