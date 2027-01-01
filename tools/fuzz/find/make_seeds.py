#!/usr/bin/env python3
"""make_seeds.py - seeds for find's fuzzer (fuzz_find.c): a pattern, a
NUL, a name - every kind of pattern element, UTF-8 valid and broken, and
command lines (words split at newlines)."""
import os
import sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
pairs = [
    (b"*.txt", b"a.txt"), (b"a*b*c", b"aXbYc"), (b"[a-z]?", b"q1"),
    (b"[!abc]", b"d"), (b"[]]", b"]"), (b"[\\]x]", b"x"), (b"\\*", b"*"),
    (b"x[", b"x["), ("caf?".encode(), "café".encode()),
    ("[à-ÿ]".encode(), "é".encode()), (b"?", b"\xff"), (b"??", b"\xc3\x28"),
    (b"a*" * 40 + b"b", b"a" * 200), (b"*", b""), (b"", b""),
    (b"-name\n*.c\n-type\nf,d\n-maxdepth\n3", b""),
    (b"/a\nb\n-mindepth\n1\n-newer\nref", b""), (b"-type\nx", b""),
    (b"--\nx\n-name", b""),
]
for n, (p, s) in enumerate(pairs):
    with open(os.path.join(out, "seed-%03d" % n), "wb") as f:
        f.write(p + b"\0" + s)
