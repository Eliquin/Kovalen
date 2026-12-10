#!/usr/bin/env python3
"""licenses_check.py - the stick's licence notices are all there (PLAN.md K259).

    licenses_check.py LICENSES_DIR TCC_KAPP [--firmware]

LICENSES_DIR is what tools/make_licenses.sh made (build/licenses, the
stick's /res/licenses); TCC_KAPP is build/kapps/tcc.kapp. Checked:

  - INDEX.txt lists every third-party part the stick carries (the list
    below: add a part here when one is added to the stick), each with
    all six fields filled in;
  - each text it names in /res/licenses is there, holds that licence (a
    phrase of it: an extraction that matched nothing would leave only
    the header) and no other text file lies about unlisted;
  - tcc.kapp carries TinyCC's COPYING (LGPL 2.1), SOURCE.txt naming the
    commit tools/fetch_tcc.sh fetches, and musl's COPYRIGHT.

The KTEST licenses_index_lists_every_part (src/fs/licenses_test.c)
checks the same index on the booted stick.
"""
import os
import re
import sys
import zipfile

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
    "FFmpeg": None,                         # its text is in video.kapp (K332)
    "dav1d": None,                          # likewise
    "TinyCC": None,                         # its text is in tcc.kapp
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
    if len(args) != 2:
        sys.exit(__doc__)
    folder, kapp = args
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

    # tcc.kapp: TinyCC's licence, where its source is, musl's notice.
    commit = None
    with open("tools/fetch_tcc.sh", encoding="utf-8") as f:
        m = re.search(r'^COMMIT="([0-9a-f]{40})"', f.read(), re.M)
        commit = m.group(1) if m else None
    if commit is None:
        fail("tools/fetch_tcc.sh names no COMMIT")
    tcc = named.get("TinyCC", {})
    if commit and commit not in tcc.get("version", "") + tcc.get("source", ""):
        fail("INDEX.txt's TinyCC doesn't name commit %s" % commit)
    with zipfile.ZipFile(kapp) as z:
        names = set(z.namelist())
        want = {
            "licenses/COPYING.txt": ("GNU LESSER GENERAL PUBLIC LICENSE", "Version 2.1"),
            "licenses/SOURCE.txt": (commit or "TinyCC", "built unchanged"),
            "licenses/musl-COPYRIGHT.txt": ("musl as a whole is licensed",
                                            "Permission is hereby granted"),
        }
        for member, phrases in want.items():
            if member not in names:
                fail("tcc.kapp has no %s" % member)
                continue
            body = z.read(member).decode("utf-8", "replace")
            for phrase in phrases:
                if phrase.lower() not in body.lower():
                    fail("tcc.kapp's %s doesn't hold %r" % (member, phrase))
            if re.search(r"@[A-Z_]+@", body):
                fail("tcc.kapp's %s has a placeholder left" % member)
        installed = tcc.get("text", "")
        if not installed.startswith("/InstalledApps/tcc/") or \
                installed[len("/InstalledApps/tcc/"):] not in names:
            fail("INDEX.txt's TinyCC text %r is not a file of tcc.kapp" % installed)

    if failures:
        print("licenses_check: %d problem(s)" % failures)
        return 1
    print("licenses_check: %d parts listed, every text there; tcc.kapp carries its notices"
          % len(named))
    return 0


if __name__ == "__main__":
    sys.exit(main())
