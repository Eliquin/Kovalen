#!/usr/bin/env python3
"""make-kapps.py - the sample app and hostile packages for the install tests.

    make-kapps.py OUT_DIR PROGRAM APP_DIR ICON

PROGRAM is the sample app's built program (build/apps/hello-window/
hello-window), APP_DIR its source folder (apps/hello-window: app.conf,
message.txt), ICON the picture to put in as icon.bmp. Writes into OUT_DIR:

    hello-window.kapp      the app, version 1.0          (installs)
    hello-window-2.kapp    the same app, version 2.0      (an update)
    bad-*.kapp             packages `install` must refuse, each for one
                           reason (the name says which), writing nothing

A .kapp is a zip of the app's folder with its files at the top
(user/programs/kondensar/install.c). The entries are written in a fixed
order with fixed dates, so the files are the same at every build.
"""
import io
import os
import sys
import tarfile
import warnings
import zipfile

# bad-twice.kapp holds a name twice on purpose.
warnings.filterwarnings("ignore", "Duplicate name")

DATE = (2026, 12, 1, 12, 0, 0)


def entry(name, mode=0o100644):
    info = zipfile.ZipInfo(name, DATE)
    info.external_attr = mode << 16
    info.compress_type = zipfile.ZIP_DEFLATED
    info.create_system = 3          # Unix: the mode bits mean what they say
    return info


def write(path, files):
    """files: a list of (name, bytes, mode) - written as given."""
    with zipfile.ZipFile(path, "w") as z:
        for name, data, mode in files:
            if name.endswith("/"):
                info = entry(name, 0o40755)
                info.compress_type = zipfile.ZIP_STORED
                z.writestr(info, b"")
            else:
                z.writestr(entry(name, mode), data)


def conf(version="1.0", extra="", name="hello-window", program="hello-window", requires="1"):
    return ("# hello-window: the sample installed app\n"
            "name = %s\nversion = %s\nprogram = %s\ntitle = Hello Window\n"
            "icon = icon.bmp\n"
            "description = A tiny window from an installed app\n"
            "requires = %s\nselftest = hello-window --selftest\nnetwork = no\n%s"
            % (name, version, program, requires, extra)).encode()


def newer_mark(program):
    """The program with its Kovalen mark (abi/program.h) saying ABI 2."""
    mark = b"\x08\x00\x00\x00\x04\x00\x00\x00\x01\x00\x00\x00Kovalen\x00\x01\x00\x00\x00"
    at = program.find(mark)
    assert at >= 0, "no Kovalen mark in the sample program"
    return program[:at + 20] + b"\x02" + program[at + 21:]


def newer_minor(program):
    """The program with its minor note (K889; abi/program.h) saying v1.99:
    additions this Kovalen does not have."""
    note = b"\x08\x00\x00\x00\x04\x00\x00\x00\x02\x00\x00\x00Kovalen\x00"
    at = program.find(note)
    assert at >= 0, "no minor note in the sample program"
    return program[:at + 20] + b"\x63" + program[at + 21:]


def second_note_newer_minor(program):
    """The program with a second PT_NOTE segment (one more program header,
    pointing at bytes added at the end) holding a mark and
    a minor note saying v1.99, while its own first segment stays fine: the
    loader and the installer read every note segment (review of K889)."""
    import struct
    phoff, = struct.unpack_from("<Q", program, 32)
    phentsize, phnum = struct.unpack_from("<HH", program, 54)
    notes = (b"\x08\x00\x00\x00\x04\x00\x00\x00\x01\x00\x00\x00Kovalen\x00\x01\x00\x00\x00"
             b"\x08\x00\x00\x00\x04\x00\x00\x00\x02\x00\x00\x00Kovalen\x00\x63\x00\x00\x00")
    out = bytearray(program)
    while len(out) % 4:
        out.append(0)
    at = len(out)
    out += notes
    # One more program header after the table: the bytes there must be
    # unused (zero, before the first segment's data).
    h = phoff + phnum * phentsize
    first = min(struct.unpack_from("<Q", out, phoff + i * phentsize + 8)[0]
                for i in range(phnum)
                if struct.unpack_from("<Q", out, phoff + i * phentsize + 32)[0] > 0)
    assert h + phentsize <= first and not any(out[h:h + phentsize]), \
        "no room for one more program header in the sample program"
    # p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align
    struct.pack_into("<IIQQQQQQ", out, h, 4, 4, at, 0, 0, len(notes), len(notes), 4)
    struct.pack_into("<H", out, 56, phnum + 1)
    return bytes(out)


def main():
    out, program_path, app_dir, icon_path = sys.argv[1:5]
    os.makedirs(out, exist_ok=True)
    program = open(program_path, "rb").read()
    icon = open(icon_path, "rb").read()
    message = open(os.path.join(app_dir, "message.txt"), "rb").read()

    def app(version="1.0", **kw):
        return [("app.conf", conf(version, **kw), 0o100644),
                ("hello-window", program, 0o100755),
                ("icon.bmp", icon, 0o100644),
                ("data/", b"", 0),
                ("data/message.txt", message, 0o100644),
                ("message.txt", message, 0o100644)]

    write(os.path.join(out, "hello-window.kapp"), app())
    write(os.path.join(out, "hello-window-2.kapp"), app("2.0"))

    bad = {
        # Names that would land outside the app's folder.
        "slip": app() + [("../evil.txt", b"x", 0o100644)],
        "absolute": app() + [("/tmp/evil.txt", b"x", 0o100644)],
        "backslash": app() + [("..\\evil.txt", b"x", 0o100644)],
        # A link (to anything) is never part of an app.
        "link": app() + [("link", b"/bin/hello", 0o120777)],
        # app.conf: missing, damaged, naming a missing program, a bad name,
        # a system program's name.
        "noconf": app()[1:],
        "conf": [("app.conf", conf(extra="colour = red\n"), 0o100644)] + app()[1:],
        "noprogram": [("app.conf", conf(program="missing"), 0o100644)] + app()[1:],
        "badname": [("app.conf", conf(name="Hello Window"), 0o100644)] + app()[1:],
        "sysname": [("app.conf", conf(name="hello", program="hello-window"), 0o100644)]
                   + app()[1:],
        # terminal = ...: typed into a shell, so nothing the shell reads
        # specially, and only the app's own program.
        "terminal": [("app.conf", conf(extra="terminal = hello-window; reboot\n"),
                      0o100644)] + app()[1:],
        "terminalname": [("app.conf", conf(extra="terminal = reboot\n"), 0o100644)]
                        + app()[1:],
        # The app interface (docs/APPS-SDK.md section 1): one this system
        # does not run, a nonsense one, a program with no Kovalen mark, a
        # program built for a newer interface than app.conf says.
        "requiresnew": [("app.conf", conf(requires="2"), 0o100644)] + app()[1:],
        "requireszero": [("app.conf", conf(requires="0"), 0o100644)] + app()[1:],
        "nomark": [("app.conf", conf(program="message.txt"), 0o100644)] + app()[1:],
        "marknewer": [app()[0], ("hello-window", newer_mark(program), 0o100755)] + app()[2:],
        # Built for later additions (v1.99) than this Kovalen has (K889).
        "minornewer": [app()[0], ("hello-window", newer_minor(program), 0o100755)] + app()[2:],
        # The same in a second note segment, the first one fine (review of K889).
        "minorsecond": [app()[0], ("hello-window", second_note_newer_minor(program), 0o100755)]
                       + app()[2:],
        # selftest = ...: the same rules as terminal.
        "selftest": [("app.conf", conf(extra="").replace(b"selftest = hello-window --selftest",
                                                          b"selftest = reboot"), 0o100644)]
                    + app()[1:],
        # The same name twice: which one would be installed?
        "twice": app() + [("message.txt", b"the other one\n", 0o100644)],
        # A zip bomb: 24 MiB of zeros, deflated more than 1000 to 1.
        "bomb": app() + [("zeros.bin", bytes(24 << 20), 0o100644)],
    }
    for reason, files in bad.items():
        write(os.path.join(out, "bad-%s.kapp" % reason), files)

    # A damaged package: one byte of the program's data changed (its
    # CRC-32 no longer agrees).
    data = bytearray(open(os.path.join(out, "hello-window.kapp"), "rb").read())
    at = data.find(b"hello-window", data.find(b"PK\x03\x04", 1)) + 200
    data[at] ^= 0xFF
    open(os.path.join(out, "bad-crc.kapp"), "wb").write(data)

    # Not a zip: a tar of the same files named .kapp.
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w", format=tarfile.USTAR_FORMAT) as t:
        for name, content, mode in app():
            if name.endswith("/"):
                continue
            info = tarfile.TarInfo(name)
            info.size = len(content)
            info.mtime = 1796000000
            info.mode = mode & 0o777
            t.addfile(info, io.BytesIO(content))
    open(os.path.join(out, "bad-tar.kapp"), "wb").write(buffer.getvalue())

    with open(os.path.join(out, "names.txt"), "w") as f:
        for name in sorted(os.listdir(out)):
            if name.endswith(".kapp"):
                f.write(name + "\n")


if __name__ == "__main__":
    main()
