#!/usr/bin/env python3
"""app_interface.py - Kovalen's app interface, frozen (docs/APPS-SDK.md 1).

    app_interface.py check    every number of every frozen version still
                              there, unchanged (run by every kernel build)
    app_interface.py show     what the headers hold now, in the lock's format
    app_interface.py freeze N write src/abi/interface/vN.lock from the
                              headers (only when starting version N)

An app is linked statically against Kovalen's C library and the bridge,
so what it was built with is frozen inside it: the system call numbers,
the structures it passes, the window protocol's messages. The app
interface is that set, numbered (abi/program.h's KOVALEN_NOTE_ABI, in
every program's Kovalen mark and in app.conf's `requires`).

A version's lock lists every name and number of the interface's headers
(APP_HEADERS): enum values, #define'd numbers and the sizes the headers
assert (_Static_assert(sizeof(struct x) == n)). The check fails if any
locked entry is gone or has another value: that would break the apps
built for that version. New entries are fine - an addition, which apps
built before it never use. A change that must break something is a new
version: a new lock, KOVALEN_NOTE_ABI raised, and the kernel decides how
long it still runs the old one (KOVALEN_NOTE_ABI_MIN).

The system-only headers (the service channels, Disks, the System
Monitor's) are not in it: those programs ship in the image with the
kernel and change with it. Their system call NUMBERS are still locked
(syscall.h is in the set): a number is never given to another call.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOCK_DIR = os.path.join(ROOT, "src", "abi", "interface")

APP_HEADERS = [
    "src/abi/syscall.h", "src/abi/program.h", "src/abi/errno.h",
    "src/abi/file.h", "src/abi/process.h", "src/abi/thread.h",
    "src/abi/memory.h", "src/abi/signal.h", "src/abi/clock.h",
    "src/abi/pipe.h", "src/abi/socket.h", "src/abi/net.h",
    "src/abi/audio.h", "src/abi/display.h", "src/abi/input.h",
    "src/abi/clipboard.h", "src/abi/log.h", "src/abi/exceptions.h",
    "user/wm/protocol.h",
]

# The interface's own numbers: raising them is how a version is added.
UNLOCKED = {"KOVALEN_NOTE_ABI", "KOVALEN_NOTE_ABI_MIN"}

# What the headers hold is read by the compiler, not guessed from the
# text: clang's syntax tree gives every enum constant (with or without an
# "= n") and every struct and union with its fields; a small program,
# built and run on the build machine (x86-64, the same layout as
# Kovalen's), then prints their values, sizes, alignments and offsets.
# #define'd numbers come from the text (macros are gone from the tree),
# and are evaluated by the same program.
DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Z][A-Z0-9_]*)\s+(.+?)\s*(?:/[*/].*)?$")
INTEGER_EXPR = re.compile(r"^[\s0-9A-Za-z_()+\-*/%<>|&~^]+$")
CFLAGS = ["-std=gnu11", "-ffreestanding", "-I", os.path.join(ROOT, "src"),
          "-I", os.path.join(ROOT, "user")]


def is_integer_expression(value):
    # Numbers, operators and other macros' names; not strings, casts to
    # types or calls (lower-case words other than the suffixes).
    if not INTEGER_EXPR.match(value):
        return False
    for word in re.findall(r"[A-Za-z_][A-Za-z0-9_]*", value):
        if not re.match(r"^[A-Z][A-Z0-9_]*$", word) and \
           not re.match(r"^(0[xX])?[0-9A-Fa-f]*[uUlL]*$", word):
            return False
    return bool(re.search(r"[0-9]", value)) or bool(re.search(r"[A-Z]", value))


def run(cmd, **kw):
    import subprocess
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        sys.exit("app_interface.py: %s failed" % cmd[0])
    return r.stdout


def current():
    """{name: value} for every header in APP_HEADERS."""
    import json
    import tempfile
    paths = {os.path.join(ROOT, rel): rel.split("/")[-1] for rel in APP_HEADERS}
    with tempfile.TemporaryDirectory() as tmp:
        unit = os.path.join(tmp, "all.c")
        with open(unit, "w") as f:
            for rel in APP_HEADERS:
                f.write('#include "%s"\n' % os.path.join(ROOT, rel))
        ast = json.loads(run(["clang"] + CFLAGS + ["-fsyntax-only", "-Xclang", "-ast-dump=json", unit]))

        entries = []                    # (key, C expression)
        state = {"file": None}

        def file_of(node):
            # clang's JSON gives a location's file only when it changes.
            loc = node.get("loc", {})
            for part in (loc, loc.get("expansionLoc", {}), loc.get("spellingLoc", {})):
                if "file" in part:
                    state["file"] = part["file"]
                    break
            return state["file"]

        def walk(node):
            f = file_of(node)
            short = paths.get(os.path.realpath(f)) if f else None
            kind = node.get("kind")
            if short and kind == "EnumConstantDecl":
                entries.append(("%s:%s" % (short, node["name"]), node["name"]))
            if short and kind == "RecordDecl" and node.get("completeDefinition") and node.get("name"):
                tag = "%s %s" % (node["tagUsed"], node["name"])
                entries.append(("%s:sizeof(%s)" % (short, tag), "sizeof(%s)" % tag))
                entries.append(("%s:alignof(%s)" % (short, tag), "_Alignof(%s)" % tag))
                for field in fields(node):
                    entries.append(("%s:offsetof(%s, %s)" % (short, tag, field),
                                    "__builtin_offsetof(%s, %s)" % (tag, field)))
            for child in node.get("inner", []):
                walk(child)

        def fields(record):
            out = []
            for child in record.get("inner", []):
                if child.get("kind") == "FieldDecl" and child.get("name") and not child.get("isBitfield"):
                    out.append(child["name"])
                elif child.get("kind") == "IndirectFieldDecl" and child.get("name"):
                    out.append(child["name"])
            return out

        walk(ast)

        for path, short in sorted(paths.items(), key=lambda p: p[1]):
            for line in open(path):
                m = DEFINE_RE.match(line)
                if m and "(" not in line[line.index(m.group(1)) + len(m.group(1)):][:1] \
                        and is_integer_expression(m.group(2)):
                    entries.append(("%s:%s" % (short, m.group(1)), m.group(1)))

        seen = set()
        program = os.path.join(tmp, "show.c")
        with open(program, "w") as f:
            f.write("#include <stdio.h>\n")
            for rel in APP_HEADERS:
                f.write('#include "%s"\n' % os.path.join(ROOT, rel))
            f.write("int main(void)\n{\n")
            for key, expr in entries:
                if key in seen:
                    continue
                seen.add(key)
                f.write('    printf("%%s %%lld\\n", "%s", (long long)(%s));\n' % (key, expr))
            f.write("    return 0;\n}\n")
        exe = os.path.join(tmp, "show")
        run(["clang"] + CFLAGS[:1] + ["-I", CFLAGS[3], "-I", CFLAGS[5], "-w", "-o", exe, program])
        found = {}
        for line in run([exe]).splitlines():
            key, value = line.rsplit(" ", 1)
            if key.split(":", 1)[1] not in UNLOCKED:
                found[key] = int(value)
        return found


def write_lock(entries, out):
    for key in sorted(entries):
        out.write("%s %d\n" % (key, entries[key]))


def read_lock(path):
    entries = {}
    for n, line in enumerate(open(path), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        key, value = line.rsplit(" ", 1)
        entries[key] = int(value)
    return entries


def locks():
    if not os.path.isdir(LOCK_DIR):
        return []
    out = []
    for name in os.listdir(LOCK_DIR):
        m = re.match(r"v(\d+)\.lock$", name)
        if m:
            out.append((int(m.group(1)), os.path.join(LOCK_DIR, name)))
    return sorted(out)


def newest_abi():
    text = open(os.path.join(ROOT, "src/abi/program.h")).read()
    return int(re.search(r"#define KOVALEN_NOTE_ABI\s+(\d+)", text).group(1))


# Counts that only say how many there are now: an app never passes them,
# so they may GROW (an addition: new system calls), never shrink. And
# limits the system gives a program, which may only be raised: a program
# built for a lower one stays inside it (wm.c's window table of the old
# size refuses the window past it itself, -EMFILE) and never relies on
# being refused at it (docs/APPS-SDK.md section 1). WM_WINDOWS_PER_PROGRAM
# went from 8 to 32 by the owner's decision (25 December 2026).
GROWS = {"syscall.h:SYS_COUNT", "protocol.h:WM_WINDOWS_PER_PROGRAM"}


def check():
    now = current()
    versions = locks()
    newest = newest_abi()
    bad = []
    if not versions or versions[-1][0] != newest:
        bad.append("src/abi/interface/v%d.lock is missing: KOVALEN_NOTE_ABI is %d "
                   "(tools/app_interface.py freeze %d)" % (newest, newest, newest))
    for version, path in versions:
        for key, value in sorted(read_lock(path).items()):
            if key not in now:
                bad.append("v%d: %s (%d) is gone" % (version, key, value))
            elif key in GROWS and now[key] > value:
                continue
            elif now[key] != value:
                bad.append("v%d: %s was %d, is %d" % (version, key, value, now[key]))
    if bad:
        sys.stderr.write("The app interface changed (docs/APPS-SDK.md section 1): apps built "
                         "for it would break.\n")
        for b in bad:
            sys.stderr.write("  " + b + "\n")
        sys.stderr.write("Put the old value back, or add a new entry instead. A change that "
                         "must break apps is a new version.\n")
        return 1
    return 0


def main():
    if len(sys.argv) >= 2 and sys.argv[1] == "check":
        sys.exit(check())
    if len(sys.argv) >= 2 and sys.argv[1] == "show":
        write_lock(current(), sys.stdout)
        return
    if len(sys.argv) == 3 and sys.argv[1] == "freeze":
        version = int(sys.argv[2])
        path = os.path.join(LOCK_DIR, "v%d.lock" % version)
        if os.path.exists(path):
            sys.exit("%s exists: a frozen version is never rewritten" % path)
        os.makedirs(LOCK_DIR, exist_ok=True)
        with open(path, "w") as out:
            out.write("# Kovalen app interface v%d, frozen (tools/app_interface.py; "
                      "docs/APPS-SDK.md section 1).\n" % version)
            out.write("# Never edit: every entry stays, with this value, for as long as "
                      "Kovalen runs v%d apps.\n" % version)
            write_lock(current(), out)
        print("wrote", path)
        return
    sys.exit(__doc__)


if __name__ == "__main__":
    main()
