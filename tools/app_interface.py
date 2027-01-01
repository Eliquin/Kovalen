#!/usr/bin/env python3
"""app_interface.py - Kovalen's app interface, frozen (docs/APPS-SDK.md 1).

    app_interface.py check    every number of every frozen lock still
                              there, unchanged (run by every kernel build);
                              lists the additions no lock holds yet
    app_interface.py check --release
                              the same, and an addition no lock holds fails
                              (a release kernel: what ships is frozen)
    app_interface.py show     what the headers hold now, in the lock's format
    app_interface.py freeze N write src/abi/interface/vN.lock from the
                              headers (only when starting version N)
    app_interface.py freeze-additions
                              write the next vN.M.lock with the additions no
                              lock holds (frozen from then on, like vN's)

An app is linked statically against Kovalen's C library and the bridge,
so what it was built with is frozen inside it: the system call numbers,
the structures it passes, the window protocol's messages. The app
interface is that set, numbered (abi/program.h's KOVALEN_NOTE_ABI, in
every program's Kovalen mark and in app.conf's `requires`).

A version's lock lists every name and number of the interface's headers
(APP_HEADERS): enum values, #define'd numbers (hex too, and macros over
several lines), one-argument macros at two sample arguments, string
macros (a hash of the text), and every structure's size, alignment,
field offsets and field types (a hash of the type as the compiler
spells it). Additions after vN.lock was written are frozen into vN.1,
vN.2 ... (freeze-additions): checked exactly like vN. The check fails if any
locked entry is gone or has another value: that would break the apps
built for that version. New entries are fine - an addition, which apps
built before it never use. A change that must break something is a new
version: a new lock, KOVALEN_NOTE_ABI raised, and the kernel decides how
long it still runs the old one (KOVALEN_NOTE_ABI_MIN).

The headers <kovalen.h> pulls into every program are all in it (K889):
volume.h, disk.h, stats.h, hwinfo.h and session.h too, since an app can
use them whether or not they were meant for it. SYS_SECURITY's
operations that any program may call are in it too (audit 14): the
"anyone" ones and their structures, split out into security_app.h, and
the agents' (agent.h: a person makes and runs their own agents, an
agent-run program asks AGENT_SELF and AGENT_ASK - the AI partnership's
surface, docs/AI.md 3.1). Only the service channels (accountservice.h,
netservice.h, init.h) and root's and the security service's operations
(security.h) stay out: their programs ship in the image with the kernel
and change with it. Their system call NUMBERS are still locked
(syscall.h is in the set): a number is never given to another call.

THE MINOR NUMBER (K889). KOVALEN_NOTE_ABI_MINOR in abi/program.h is the
newest vN.M of the newest version this kernel runs, and every program
carries the M it was built with in a second note (KOVALEN_NOTE_MINOR).
The loader refuses a program of version N whose M is newer than the
kernel's - an app built for additions an older kernel lacks - instead of
letting its new calls fail one by one. `check` makes sure the number
matches the newest lock; freeze-additions says when to raise it.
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
    "src/abi/camera.h",                 # syscall.h's SYS_CAMERA (audit 6)
    "user/wm/protocol.h",
    # What <kovalen.h> pulls into every program as well (K889: until then
    # unlocked, so an app using them could break unseen).
    "src/abi/volume.h", "src/abi/disk.h", "src/abi/stats.h",
    "src/abi/hwinfo.h", "src/abi/session.h",
    # SYS_SECURITY's app-callable operations (audit 14; until then only
    # the call's number was locked).
    "src/abi/security_app.h", "src/abi/agent.h",
]

# The interface's own numbers: raising them is how a version is added.
UNLOCKED = {"KOVALEN_NOTE_ABI", "KOVALEN_NOTE_ABI_MIN", "KOVALEN_NOTE_ABI_MINOR"}

# What the headers hold is read by the compiler, not guessed from the
# text: clang's syntax tree gives every enum constant (with or without an
# "= n") and every struct and union with its fields; a small program,
# built and run on the build machine (x86-64, the same layout as
# Kovalen's), then prints their values, sizes, alignments and offsets.
# #define'd numbers come from the text (macros are gone from the tree),
# and are evaluated by the same program.
DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Z][A-Z0-9_]*)\s+(.+?)\s*(?:/[*/].*)?$")
DEFINE_FN_RE = re.compile(r"^\s*#\s*define\s+([A-Z][A-Z0-9_]*)\(([a-z_][a-z0-9_]*)\)\s+(.+?)\s*(?:/[*/].*)?$")
# Several arguments (audit 14: NET_IPV4(a, b, c, d) was skipped).
DEFINE_FNN_RE = re.compile(r"^\s*#\s*define\s+([A-Z][A-Z0-9_]*)\(\s*([a-z_][a-z0-9_]*(?:\s*,\s*[a-z_][a-z0-9_]*)+)\s*\)\s+(.+?)\s*(?:/[*/].*)?$")
STRING_RE = re.compile(r'^"((?:[^"\\]|\\.)*)"$')
# Adjacent string literals ("a" "b": a refusal text over several lines).
STRINGS_RE = re.compile(r'^(?:"(?:[^"\\]|\\.)*"\s*)+$')
NUMBER_RE = re.compile(r"\b(?:0[xX][0-9A-Fa-f]+|[0-9]+)[uUlL]*\b")
INTEGER_EXPR = re.compile(r"^[\s0-9A-Za-z_()+\-*/%<>|&~^=!]+$")
CFLAGS = ["-std=gnu11", "-ffreestanding", "-I", os.path.join(ROOT, "src"),
          "-I", os.path.join(ROOT, "user")]


def is_integer_expression(value):
    # Numbers, operators and other macros' names; not strings, casts to
    # types or calls (lower-case words other than the suffixes).
    if not INTEGER_EXPR.match(value):
        return False
    # Numbers first, whole (0x7FFu once split into "x7FFu", which matched
    # nothing, and every hex #define was silently left out; audit 6).
    for word in re.findall(r"[A-Za-z_][A-Za-z0-9_]*", NUMBER_RE.sub("0", value)):
        if not re.match(r"^[A-Z][A-Z0-9_]*$", word):
            return False
    return bool(re.search(r"[0-9]", value)) or bool(re.search(r"[A-Z]", value))


def text_hash(text):
    """A stable number for a text (FNV-1a, 63 bits): a type's spelling or
    a string macro, so the lock's one format (name number) holds them."""
    h = 0xcbf29ce484222325
    for b in text.encode():
        h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h & 0x7FFFFFFFFFFFFFFF


def logical_lines(path):
    """The file's lines with backslash continuations joined (a #define
    over several lines is one)."""
    out, held = [], ""
    for line in open(path):
        line = line.rstrip("\n")
        if line.endswith("\\"):
            held += line[:-1] + " "
            continue
        out.append(held + line)
        held = ""
    if held:
        out.append(held)
    return out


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
        hashed = {}                     # key: number, from the text
        skipped = SKIPPED               # #defines of no kind it locks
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
                for field, qual in fields(node):
                    entries.append(("%s:offsetof(%s, %s)" % (short, tag, field),
                                    "__builtin_offsetof(%s, %s)" % (tag, field)))
                    if qual is not None:    # same size, other type: caught too
                        hashed["%s:type(%s, %s)" % (short, tag, field)] = text_hash(qual)
            for child in node.get("inner", []):
                walk(child)

        def fields(record):
            out = []
            # The members of an anonymous union or structure inside it
            # (clang lists them as IndirectFieldDecl): their types are
            # locked too (K1243: a field moved into a union keeps its
            # type's entry, so the move is seen as the addition it is).
            inside = {}
            for child in record.get("inner", []):
                if child.get("kind") == "RecordDecl" and not child.get("name"):
                    for name, qual in fields(child):
                        inside.setdefault(name, qual)
            for child in record.get("inner", []):
                if child.get("kind") == "FieldDecl" and child.get("name") and not child.get("isBitfield"):
                    ty = child.get("type", {})
                    out.append((child["name"], ty.get("desugaredQualType", ty.get("qualType"))))
                elif child.get("kind") == "IndirectFieldDecl" and child.get("name"):
                    out.append((child["name"], inside.get(child["name"])))
            return out

        walk(ast)

        for path, short in sorted(paths.items(), key=lambda p: p[1]):
            for line in logical_lines(path):
                if re.match(r"^\s*#\s*define\s+[A-Z][A-Z0-9_]*_H\s*$", line):
                    continue            # the include guard
                m = DEFINE_RE.match(line)
                if m and "(" not in line[line.index(m.group(1)) + len(m.group(1)):][:1]:
                    value = m.group(2).strip()
                    if is_integer_expression(value):
                        entries.append(("%s:%s" % (short, m.group(1)), m.group(1)))
                    elif STRING_RE.match(value):
                        hashed["%s:%s#text" % (short, m.group(1))] = text_hash(value)
                    elif STRINGS_RE.match(value):
                        # Several literals: their joined text (audit 14).
                        joined = '"%s"' % "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', value))
                        hashed["%s:%s#text" % (short, m.group(1))] = text_hash(joined)
                    elif value.startswith("{"):
                        # An initialiser (a GUID's bytes a program passes):
                        # its text, spaces folded (audit 14).
                        hashed["%s:%s#text" % (short, m.group(1))] = \
                            text_hash(re.sub(r"\s+", " ", value))
                    else:
                        skipped.append("%s:%s" % (short, m.group(1)))
                    continue
                m = DEFINE_FNN_RE.match(line)
                if m:
                    name, params, body = m.groups()
                    plain = body
                    for i, param in enumerate(p.strip() for p in params.split(",")):
                        plain = re.sub(r"\b%s\b" % param, str(i + 1), plain)
                    plain = re.sub(r"\(\s*(?:unsigned\s+)?(?:int|long|u?int(?:8|16|32|64)_t)\s*\)",
                                   "", plain)
                    if is_integer_expression(plain):
                        count = len(params.split(","))
                        sample = ", ".join(str(i + 1) for i in range(count))
                        entries.append(("%s:%s(%s)" % (short, name, sample),
                                        "%s(%s)" % (name, sample)))
                    else:
                        skipped.append("%s:%s()" % (short, name))
                    continue
                m = DEFINE_FN_RE.match(line)
                if m:
                    # One argument: its value at two samples (EXIT_SIGNALED's
                    # base, a flag bit's shift) - what a program built with it
                    # computed.
                    name, param, body = m.groups()
                    plain = re.sub(r"\b%s\b" % param, "1", body)
                    plain = re.sub(r"\(\s*(?:unsigned\s+)?(?:int|long|u?int(?:8|16|32|64)_t)\s*\)",
                                   "", plain)
                    if is_integer_expression(plain):
                        # (-1105, -1205: inside the exit-code ranges the
                        # EXIT_IS_* tests decode)
                        samples = (1, 9, -1105, -1205) if name.startswith("EXIT_") else (1, 9)
                        for sample in samples:
                            entries.append(("%s:%s(%d)" % (short, name, sample),
                                            "%s(%d)" % (name, sample)))
                    else:
                        skipped.append("%s:%s()" % (short, name))
                    continue
                if re.match(r"^\s*#\s*define\s", line):
                    skipped.append("%s:%s" % (short, line.split()[1] if len(line.split()) > 1
                                              else line.strip()))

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
        found.update(hashed)
        return found


# The #defines current() could lock as none of its kinds (audit 14): said
# by `check`, so a new kind of macro can't drop out of the lock unseen.
SKIPPED = []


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
        m = re.match(r"v(\d+)(?:\.(\d+))?\.lock$", name)
        if m:
            out.append(((int(m.group(1)), int(m.group(2) or 0)), os.path.join(LOCK_DIR, name)))
    return sorted(out)


def lock_name(version):
    major, minor = version
    return "v%d" % major if minor == 0 else "v%d.%d" % (major, minor)


def newest_abi():
    text = open(os.path.join(ROOT, "src/abi/program.h")).read()
    return int(re.search(r"#define KOVALEN_NOTE_ABI\s+(\d+)", text).group(1))


def kernel_minor():
    text = open(os.path.join(ROOT, "src/abi/program.h")).read()
    m = re.search(r"#define KOVALEN_NOTE_ABI_MINOR\s+(\d+)", text)
    return int(m.group(1)) if m else None


# The start files carry the minor in their KOVALEN_NOTE_MINOR note, written
# by hand (an assembler file and an asm block): checked against program.h
# here, so one forgotten when the number is raised fails the build instead
# of making that runtime's programs under-report it (audit 14, R4-L10).
START_FILES = [
    ("user/lib/crt0.asm", r"dd\s+(\d+)\s*;\s*KOVALEN_NOTE_ABI_MINOR"),
    ("user/musl/overlay/arch/x86_64/crt_arch.h",
     r"\.long\s+(\d+)\s*\\n\"\s*/\*\s*KOVALEN_NOTE_ABI_MINOR"),
]


def start_file_minors():
    """[(path, the minor it carries, or None if its note is not found)]"""
    found = []
    for path, pattern in START_FILES:
        text = open(os.path.join(ROOT, path)).read()
        m = re.findall(pattern, text)
        found.append((path, int(m[0]) if len(m) == 1 else None))
    return found


def newest_minor(versions, newest):
    return max([v[1] for v, _ in versions if v[0] == newest] + [0])


# Counts that only say how many there are now: an app never passes them,
# so they may GROW (an addition: new system calls), never shrink. And
# limits the system gives a program, which may only be raised: a program
# built for a lower one stays inside it (wm.c's window table of the old
# size refuses the window past it itself, -EMFILE) and never relies on
# being refused at it (docs/APPS-SDK.md section 1). WM_WINDOWS_PER_PROGRAM
# went from 8 to 32 by the owner's decision (25 December 2026).
# PROCESS_SPAWN_ALL_FLAGS is "every flag this kernel knows" (K1066): each
# new flag raises it; an app passes the flags it means, never the mask.
# AGENT_LAST is the last agent operation of SYS_SECURITY (K1433 added
# AGENT_SERVICE_REFUSED after AGENT_STOP_KEY): a count like SYS_COUNT.
GROWS = {"syscall.h:SYS_COUNT", "protocol.h:WM_WINDOWS_PER_PROGRAM",
         "process.h:PROCESS_SPAWN_ALL_FLAGS", "agent.h:AGENT_LAST"}

# Structures that grow by the hwinfo rule (abi/hwinfo.h, "GROWING WITHOUT
# BREAKING"; docs/APPS-SDK.md section 1, "Structures that grow"): fields
# only ever appended, the caller's size decides what it gets. Their size
# may grow; every field's offset and type stays locked.
GROWS_SIZE_IN = {"hwinfo.h"}


def may_grow(key):
    if key in GROWS:
        return True
    header, _, name = key.partition(":")
    return header in GROWS_SIZE_IN and name.startswith("sizeof(")


def unfrozen(now, versions):
    held = set()
    for _, path in versions:
        held.update(read_lock(path))
    return sorted(k for k in now if k not in held)


def check(release=False):
    now = current()
    versions = locks()
    newest = newest_abi()
    bad = []
    if not versions or max(v[0] for v, _ in versions) != newest:
        bad.append("src/abi/interface/v%d.lock is missing: KOVALEN_NOTE_ABI is %d "
                   "(tools/app_interface.py freeze %d)" % (newest, newest, newest))
    for version, path in versions:
        name = lock_name(version)
        for key, value in sorted(read_lock(path).items()):
            if key not in now:
                bad.append("%s: %s (%d) is gone" % (name, key, value))
            elif may_grow(key) and now[key] > value:
                continue
            elif now[key] != value:
                bad.append("%s: %s was %d, is %d" % (name, key, value, now[key]))
    minor = kernel_minor()
    if versions and minor != newest_minor(versions, newest):
        bad.append("KOVALEN_NOTE_ABI_MINOR (abi/program.h) is %s, the newest lock is %s: "
                   "set it to %d, and the start files' minor note with it (user/lib/crt0.asm, "
                   "user/musl/overlay/arch/x86_64/crt_arch.h)"
                   % (minor, lock_name((newest, newest_minor(versions, newest))),
                      newest_minor(versions, newest)))
    if SKIPPED:
        # Not an error (it may be a macro an app never computes with), but
        # never silent: a new kind of #define must be locked or answered
        # for here (audit 14; the hex numbers of audit 6 were this).
        sys.stderr.write("app_interface.py: %d #define(s) of no kind the lock holds: %s\n"
                         % (len(SKIPPED), ", ".join(sorted(set(SKIPPED)))))
    for path, carried in start_file_minors():
        if carried is None:
            bad.append("%s: its KOVALEN_NOTE_MINOR note (one, with the comment "
                       "KOVALEN_NOTE_ABI_MINOR) was not found" % path)
        elif carried != minor:
            bad.append("%s carries minor %d, KOVALEN_NOTE_ABI_MINOR (abi/program.h) is %s: "
                       "set it there too" % (path, carried, minor))
    added = unfrozen(now, versions)
    if added:
        # An addition is fine while it is being made; what a release ships
        # is frozen, or a later change to it would break apps unseen.
        # (All of them for a release: each one it refuses is named.)
        shown = added if release else added[:20]
        say = "\n".join("  " + k for k in shown) + \
              ("\n  ... and %d more" % (len(added) - len(shown)) if len(added) > len(shown) else "")
        sys.stderr.write("app_interface.py: %d addition(s) no lock holds yet "
                         "(tools/app_interface.py freeze-additions):\n%s\n" % (len(added), say))
        if release:
            bad.append("%d addition(s) not frozen: a release ships only a frozen interface"
                       % len(added))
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
        sys.exit(check(release="--release" in sys.argv[2:]))
    if len(sys.argv) == 2 and sys.argv[1] == "freeze-additions":
        now = current()
        versions = locks()
        newest = newest_abi()
        added = unfrozen(now, versions)
        if not added:
            print("nothing to freeze: every entry is in a lock")
            return
        minor = max([v[1] for v, _ in versions if v[0] == newest] + [0]) + 1
        path = os.path.join(LOCK_DIR, "v%d.%d.lock" % (newest, minor))
        with open(path, "w") as out:
            out.write("# Kovalen app interface v%d, additions frozen as v%d.%d "
                      "(tools/app_interface.py freeze-additions; docs/APPS-SDK.md section 1).\n"
                      % (newest, newest, minor))
            out.write("# Never edit: checked exactly like v%d.lock.\n" % newest)
            write_lock({k: now[k] for k in added}, out)
        print("wrote", path, "(%d entries)" % len(added))
        print("now set KOVALEN_NOTE_ABI_MINOR to %d in src/abi/program.h, and the minor note "
              "in user/lib/crt0.asm and user/musl/overlay/arch/x86_64/crt_arch.h" % minor)
        return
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
