#!/usr/bin/env python3
"""make_seeds.py - seeds for the shortcut fuzzer (fuzz_shortcut.c): good
shortcuts (LF and CR LF, unknown keys, the root, a long path) and near
misses (another version, two targets, a relative or ".." target, a NUL,
a line too long)."""
import os
import sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
head = b"Kovalen shortcut 1\n"
seeds = [
    head + b"target=/home/anna/Projects\n",
    head.replace(b"\n", b"\r\n") + b"target=/tmp/x\r\n",
    head + b"icon=star\n\ntarget=/tmp/x\ncolour=7\n",
    head + b"target=/\n",
    head + b"target=/" + b"a" * 250 + b"\n",
    b"Kovalen shortcut 2\ntarget=/tmp/x\n",
    head + b"target=/a\ntarget=/b\n",
    head + b"target=tmp/x\n",
    head + b"target=/tmp/../etc\n",
    head + b"target=/tmp//x\n",
    head + b"target=/tmp/x\x00/etc\n",
    head + b"target=/" + b"a" * 400 + b"\n",
    head,
    b"",
    b"Projects.kshortcut",
]
for i, s in enumerate(seeds):
    with open(os.path.join(out, "seed-%03d" % i), "wb") as f:
        f.write(s)
