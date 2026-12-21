#!/usr/bin/env python3
"""make_kapp.py - pack an app's folder into a .kapp, the same at every build.

    make_kapp.py APP_FOLDER OUT.kapp [--runner PROGRAM [--notices DIR]]

A .kapp is a zip of the app's folder with its files at the top
(user/programs/kondensar/install.c). Entries are written sorted, with a
fixed date and Unix modes (folders 0755, the program and other files
with an execute bit 0755, the rest 0644), so the package's bytes depend
only on the files in it.

--runner PROGRAM: an app written in Lua (TK6; docs/APPS-SDK.md "Apps in
Lua"). Its folder holds app.conf and main.lua; PROGRAM (kui-lua) goes
into the package as the app's own program, under the name app.conf's
`program` line gives, executable. The folder must not hold a file of that
name already, and must hold main.lua. --notices DIR: the licence notices
of what the runner is built from (Lua's and musl's), each file of DIR put
in as licenses/NAME, where Settings > About and `apps` find an app's
notices. The folder must not have a licenses/ entry of that name.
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


def program_name(top):
    """The `program` line of TOP/app.conf (user/include/appconf.h)."""
    try:
        with open(os.path.join(top, "app.conf"), encoding="utf-8") as f:
            lines = f.read().splitlines()
    except OSError as e:
        sys.exit("make_kapp: can't read app.conf: %s" % e)
    for line in lines:
        key, sep, value = line.partition("=")
        if sep and key.strip() == "program":
            name = value.strip()
            if not name or "/" in name or name.startswith("."):
                sys.exit("make_kapp: app.conf's program \"%s\" is not a file name" % name)
            return name
    sys.exit("make_kapp: app.conf has no program line")


def main():
    args = sys.argv[1:]
    runner = notices = None
    if len(args) == 6 and args[2] == "--runner" and args[4] == "--notices":
        runner, notices = args[3], args[5]
        args = args[:2]
    elif len(args) == 4 and args[2] == "--runner":
        runner = args[3]
        args = args[:2]
    if len(args) != 2:
        sys.exit(__doc__)
    top, out = args
    names = []
    for root, dirs, files in os.walk(top):
        dirs.sort()
        rel = os.path.relpath(root, top)
        if rel != ".":
            names.append(rel.replace(os.sep, "/") + "/")
        for f in sorted(files):
            names.append(os.path.normpath(os.path.join(rel, f)).replace(os.sep, "/"))
    extra = {}
    runner_name = None
    if runner is not None:
        program = runner_name = program_name(top)
        if program == "kui-lua":            # /bin/kui-lua's name: kept apart
            sys.exit("make_kapp: an app's program can't be named kui-lua (the developer's runner)")
        if program in names:
            sys.exit("make_kapp: %s already has a file \"%s\": the runner goes there" % (top, program))
        if "main.lua" not in names:
            sys.exit("make_kapp: %s has no main.lua" % top)
        extra[program] = runner
        names.append(program)
        if notices is not None:
            if "licenses/" not in names:
                names.append("licenses/")
            for f in sorted(os.listdir(notices)):
                name = "licenses/" + f
                if name in names:
                    sys.exit("make_kapp: %s already has %s" % (top, name))
                extra[name] = os.path.join(notices, f)
                names.append(name)
    tmp = out + ".new"
    with zipfile.ZipFile(tmp, "w", compresslevel=9) as z:
        for name in sorted(names):
            if name.endswith("/"):
                z.writestr(entry(name, 0o40755), b"")
                continue
            path = extra.get(name, os.path.join(top, name))
            if os.path.islink(path):
                sys.exit("make_kapp: %s is a link: packages hold files only" % name)
            mode = 0o100755 if name == runner_name or os.stat(path).st_mode & 0o111 else 0o100644
            with open(path, "rb") as f:
                z.writestr(entry(name, mode), f.read())
    os.replace(tmp, out)


if __name__ == "__main__":
    main()
