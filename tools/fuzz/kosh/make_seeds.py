#!/usr/bin/env python3
"""make_seeds.py - seed lines for the kosh parser fuzzer (fuzz.mk).

Each file is one command line using a different part of kosh's syntax
(user/programs/kosh/parse.h), so the fuzzer starts deep inside it.
Usage: make_seeds.py OUTPUT_FOLDER
"""
import os
import sys

SEEDS = {
    "pipe": "ls -l /disk | search x > out ; echo done",
    "quotes": "A=1 B=\"x $L\" ; echo '$A' \"${HOME}\"/x ~/y \\| $? && a || b &",
    "redirect": "cat < in >> log # comment",
    "long": "echo " + "$L" * 16,
    "empty": "echo $E \"$E\" ''",
    # The rescue console's splitter (fuzz_shell_split.c, K71): its quoting.
    "split": "disk --out=\"/disk/My files/a.txt\" 'b c' d\\ e \"say \\\"hi\\\"\" '' x\\",
}

def main():
    if len(sys.argv) != 2:
        sys.exit("usage: make_seeds.py OUTPUT_FOLDER")
    os.makedirs(sys.argv[1], exist_ok=True)
    for name, line in SEEDS.items():
        with open(os.path.join(sys.argv[1], name), "w", encoding="utf-8") as f:
            f.write(line)

if __name__ == "__main__":
    main()
