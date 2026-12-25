#!/usr/bin/env python3
"""make_seeds.py - seeds for Notepad's encodings fuzzer
(fuzz_notepad_encoding.c): text files in each encoding Notepad reads -
UTF-8 with and without a byte order mark, UTF-16 LE and BE with and
without one (lone surrogates and pairs), Windows-1252 with its undefined
bytes - and near misses (odd UTF-16, damaged UTF-8, a binary file)."""
import os
import sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
text = "Notes: caf\u00e9, \u20ac 5, \u201cquoted\u201d\r\nline two\n"
seeds = [
    text.encode("utf-8"),
    b"\xef\xbb\xbf" + text.encode("utf-8"),
    b"\xff\xfe" + text.encode("utf-16-le"),
    b"\xfe\xff" + text.encode("utf-16-be"),
    text.encode("utf-16-le"),
    text.encode("utf-16-be"),
    "emoji \U0001F600 pair".encode("utf-16-le"),
    b"\xff\xfeA\x00\x00\xd8B\x00",                  # a lone high surrogate
    b"\xfe\xff\xdc\x00\x00A",                        # a lone low surrogate
    text.encode("cp1252"),
    bytes(range(256)),
    b"\x81\x8d\x8f\x90\x9d plain",
    b"caf\xc3\xa9 \xe9 damaged",
    b"\xff\xfeodd",
    b"\x7fELF\x02\x01\x01\x00\x00\x00",
    b"",
]
for i, s in enumerate(seeds):
    with open(os.path.join(out, "seed-%03d" % i), "wb") as f:
        f.write(s)
