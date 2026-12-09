#!/usr/bin/env python3
"""make_kapp.py - pack an app's folder into a .kapp, the same at every build.

    make_kapp.py APP_FOLDER OUT.kapp

A .kapp is a zip of the app's folder with its files at the top
(user/programs/kondensar/install.c). Entries are written sorted, with a
fixed date and Unix modes (folders 0755, the program and other files
with an execute bit 0755, the rest 0644), so the package's bytes depend
only on the files in it.
"""
import os
import sys
import zipfile

DATE = (2026, 12, 1, 12, 0, 0)


def entry(name, mode):
    info = zipfile.ZipInfo(name, DATE)
    info.external_attr = mode << 16
    info.create_system = 3          # Unix: the mode bits mean what they say
    info.compress_type = zipfile.ZIP_STORED if name.endswith("/") else zipfile.ZIP_DEFLATED
    return info


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    top, out = sys.argv[1], sys.argv[2]
    names = []
    for root, dirs, files in os.walk(top):
        dirs.sort()
        rel = os.path.relpath(root, top)
        if rel != ".":
            names.append(rel.replace(os.sep, "/") + "/")
        for f in sorted(files):
            names.append(os.path.normpath(os.path.join(rel, f)).replace(os.sep, "/"))
    tmp = out + ".new"
    with zipfile.ZipFile(tmp, "w", compresslevel=9) as z:
        for name in sorted(names):
            if name.endswith("/"):
                z.writestr(entry(name, 0o40755), b"")
                continue
            path = os.path.join(top, name)
            if os.path.islink(path):
                sys.exit("make_kapp: %s is a link: packages hold files only" % name)
            mode = 0o100755 if os.stat(path).st_mode & 0o111 else 0o100644
            with open(path, "rb") as f:
                z.writestr(entry(name, mode), f.read())
    os.replace(tmp, out)


if __name__ == "__main__":
    main()
