#!/usr/bin/env python3
"""licenses_check.py - the stick's licence notices are all there (PLAN.md K259).

    licenses_check.py LICENSES_DIR [--firmware]

LICENSES_DIR is what tools/make_licenses.sh made (build/licenses, the
stick's /res/licenses). Checked:

  - INDEX.txt lists every third-party part the stick carries (the list
    below: add a part here when one is added to the stick), each with
    all six fields filled in;
  - each text it names in /res/licenses is there, holds that licence (a
    phrase of it: an extraction that matched nothing would leave only
    the header) and no other text file lies about unlisted.

TinyCC is an app of Kovalen-apps now (tcc/ there): that repository
checks the notices tcc.kapp carries.

The KTEST licenses_index_lists_every_part (src/fs/licenses_test.c)
checks the same index on the booted stick.
"""
import os
import sys

# name in the index -> a phrase its licence text must contain.
PARTS = {
    "Limine": "Redistribution and use in source and binary forms",
    "shim and MokManager": "Redistribution and use in source and binary forms",
    "ACPICA": "Redistribution and use in source and binary forms",
    "font8x8": "public domain",
    "Inter": "SIL OPEN FONT LICENSE Version 1.1",
    "JetBrains Mono": "Apache License",
    "miniz": "Permission is hereby granted",
    "musl": "Permission is hereby granted",
    "Lua": "Permission is hereby granted",
    "zlib": "This software is provided 'as-is'",
    "SQLite": "The author disclaims copyright",
    "LibBF": "Permission is hereby granted",  # KCalculator's numbers
    "Mbed TLS": "Apache License",
    "LZ4": "Redistribution and use in source and binary forms",   # compressed memory (K851)
    "Mozilla's root certificates": "Mozilla Public License 2.0",
    "FFmpeg": None,                         # its text is in video.kapp (K332)
    "dav1d": None,                          # likewise
    "TinyCC": None,                         # its text is in tcc.kapp (Kovalen-apps)
}
FIRMWARE_PART = ("Intel Wi-Fi firmware", "Redistribution and use in binary form")
FIELDS = ("name", "version", "licence", "used in", "source", "text")
WHERE = "/res/licenses/"

failures = 0


def fail(message):
    global failures
    failures += 1
    print("licenses_check: FAILED: " + message)


def read_index(path):
    """The entries: lists of (key, value), blank-line separated, # comments."""
    entries, current = [], None
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("#"):
                continue
            if line.strip() == "":
                current = None
                continue
            key, sep, value = line.partition(":")
            if not sep:
                fail("INDEX.txt: a line that is not 'key: value': %r" % line)
                continue
            if current is None:
                current = {}
                entries.append(current)
            if key in current:
                fail("INDEX.txt: %s given twice in one entry" % key)
            current[key] = value.strip()
    return entries


def main():
    args = sys.argv[1:]
    firmware = "--firmware" in args
    args = [a for a in args if a != "--firmware"]
    if len(args) != 1:
        sys.exit(__doc__)
    folder = args[0]
    parts = dict(PARTS)
    if firmware:
        parts[FIRMWARE_PART[0]] = FIRMWARE_PART[1]

    entries = read_index(os.path.join(folder, "INDEX.txt"))
    named = {}
    for e in entries:
        for field in FIELDS:
            if not e.get(field):
                fail("INDEX.txt: %s has no %s" % (e.get("name", "an entry"), field))
        for key in e:
            if key not in FIELDS:
                fail("INDEX.txt: %s has an unknown field %r" % (e.get("name"), key))
        if e.get("name") in named:
            fail("INDEX.txt: %s listed twice" % e["name"])
        named[e.get("name")] = e
    for name in parts:
        if name not in named:
            fail("INDEX.txt does not list %s" % name)
    for name in named:
        if name not in parts:
            fail("INDEX.txt lists %s, which this check doesn't know: add it to PARTS" % name)

    # The texts on the stick: each one there, with its licence in it.
    listed = set()
    for name, phrase in parts.items():
        e = named.get(name)
        if e is None or phrase is None:
            continue
        text = e.get("text", "")
        if not text.startswith(WHERE) or "/" in text[len(WHERE):]:
            fail("%s's text %r is not in %s" % (name, text, WHERE))
            continue
        base = text[len(WHERE):]
        listed.add(base)
        path = os.path.join(folder, base)
        if not os.path.isfile(path):
            fail("%s's text %s is missing" % (name, base))
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            body = f.read()
        if phrase.lower() not in body.lower():
            fail("%s's text %s doesn't hold its licence (%r)" % (name, base, phrase))
        if not body.startswith(name + " "):
            fail("%s's text %s doesn't start with its name" % (name, base))
    for f in os.listdir(folder):
        if f.endswith(".txt") and f != "INDEX.txt" and f not in listed:
            fail("%s is in the folder but not in the index" % f)

    if failures:
        print("licenses_check: %d problem(s)" % failures)
        return 1
    print("licenses_check: %d parts listed, every text there" % len(named))
    return 0


if __name__ == "__main__":
    sys.exit(main())
