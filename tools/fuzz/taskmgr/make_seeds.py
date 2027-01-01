#!/usr/bin/env python3
"""make_seeds.py - seeds for the Task Manager's JSON string fuzzer
(fuzz_json_string.c): a buffer-size byte, then a text - plain names,
every escape, valid and broken UTF-8, NULs, long names; and, for the
strict reader json_whole (K1785), whole and broken JSON documents."""
import os
import sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
texts = [
    b"spin", b"notepad", b'quo"te', b"back\\slash", b"tab\tnew\nline\x01\x7f",
    "café €".encode(), "\U0001F600 emoji".encode(), b"\xff\xfe", b"\xc0\x80",
    b"\xed\xa0\x80", b"\xe2\x82", b"\xf4\x90\x80\x80", b"nul\x00after", b"",
    b"a" * 300, b'"' * 100, b"\x01" * 64,
    b'{"command":"ps","version":1,"programs":[{"pid":1,"name":"initk"}],"errors":[],"ok":true}',
    b'[1,-0,1.5e-3,true,false,null,"\\u00e9",{}]', b'{"a":[1,]}', b'{"a"}', b"[" * 70 + b"]" * 70,
    b'"\\u12g4"', b"01", b"1.", b"-", b"{} {}",
]
sizes = [0, 1, 2, 3, 8, 64, 255]
n = 0
for t in texts:
    for s in sizes:
        with open(os.path.join(out, "seed-%03d" % n), "wb") as f:
            f.write(bytes([s]) + t)
        n += 1
