#!/usr/bin/env python3
"""Write the frozen record of Kovalen UI's C interface (TK8a, API 1.0).

The owner froze kui's API at 1.0 on 23 December 2026 (docs/TOOLKIT.md
section 7, rule 8: symbols are only ever added; something removed or
changed gets a new name). This tool reads the public headers as the
compiler sees them (user/kui/kui.h and what it includes from user/kui:
theme.h, tokens.h) and writes a C file of compile-time checks:

  - every public function, redeclared with its 1.0 prototype: a changed
    parameter or return type is a conflicting declaration, an error;
  - every public typedef, repeated: C11 allows the same typedef twice,
    and refuses a different one;
  - every KUI_ constant and enumerator, with its 1.0 value. Some may
    only grow, and are checked with >=: a *_COUNT (a new token or kind
    is an addition), KUI_VERSION_MINOR (raised by each 1.x addition)
    and a file format's *_VERSION (a reader that learns "kui-layout 2"
    still reads 1). Every other one, limits included, stays: a limit
    that sizes a struct's array is part of its layout;
  - every field of every public struct: it is there, with the same type,
    and the struct is not smaller. A struct that starts with
    `uint32_t size` may grow at its end (rule 5), so its fields keep
    their offsets and its size may only grow; any other struct keeps its
    exact size and offsets, except one holding an array sized by a
    *_COUNT (struct kui_theme), whose arrays may grow with the tokens.

The file it writes, tests/host/kui_api_1_0.c, is committed and is the
record: the host test build/host/kui_api_test compiles it against
today's headers (make kui-host-test). It is NOT rewritten for a 1.x
change; an addition needs no change to it. A new major version (2.0,
the owner's decision) gets a new file next to it.

Usage: python3 tools/kui_api_freeze.py OUT.c   (needs gcc and gdb)
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PUBLIC = ("user/kui/kui.h", "user/kui/theme.h", "user/kui/tokens.h")
CFLAGS = ["-std=gnu11", "-DKUI_HOST", "-I" + ROOT + "/src",
          "-I" + ROOT + "/user/include", "-I" + ROOT + "/user"]


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode != 0:
        sys.exit("kui_api_freeze: %s failed:\n%s%s" % (cmd[0], r.stdout, r.stderr))
    return r.stdout


def public_file(path):
    path = os.path.normpath(os.path.join(ROOT, path)) if not os.path.isabs(path) else path
    return any(path == os.path.join(ROOT, p) for p in PUBLIC)


def preprocessed(work):
    """(defines, text): the object-like macros the public headers define,
    and the public headers' own lines after preprocessing."""
    src = os.path.join(work, "api.c")
    with open(src, "w") as f:
        f.write('#include "kui/kui.h"\n')
    out = run(["gcc"] + CFLAGS + ["-E", "-dD", src])
    defines, text, current = [], [], None
    for line in out.splitlines():
        m = re.match(r'# \d+ "([^"]+)"', line)
        if m:
            current = m.group(1)
            continue
        if current is None or not public_file(current):
            continue
        m = re.match(r"#define (KUI_[A-Z0-9_]+)(\(|\s|$)(.*)", line)
        if m:
            if m.group(2) != "(" and m.group(3).strip() and '"' not in m.group(3) \
                    and not m.group(1).endswith("_H"):
                defines.append(m.group(1))
            continue
        if not line.startswith("#"):
            text.append(line)
    return defines, "\n".join(text)


def enumerators(text):
    names = []
    for body in re.findall(r"\benum\b[^{;]*\{([^}]*)\}", text):
        for item in body.split(","):
            m = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)", item)
            if m:
                names.append(m.group(1))
    return names


def values(work, names):
    """The value of each name, or the name dropped when it is not an
    integer constant (a macro that expands to a struct, say)."""
    kept = []
    for n in names:
        probe = os.path.join(work, "probe.c")
        with open(probe, "w") as f:
            f.write('#include "kui/kui.h"\n_Static_assert((%s) == (%s), "");\n'
                    "unsigned long long v = (unsigned long long)(%s);\n" % (n, n, n))
        r = subprocess.run(["gcc"] + CFLAGS + ["-c", probe, "-o", os.devnull],
                           capture_output=True, text=True)
        if r.returncode == 0:
            kept.append(n)
    prog = os.path.join(work, "values.c")
    with open(prog, "w") as f:
        f.write('#include <stdio.h>\n#include "kui/kui.h"\nint main(void)\n{\n')
        for n in kept:
            f.write('    printf("%%s %%lld %%d\\n", "%s", (long long)(%s), (%s) < 0);\n' % (n, n, n))
        f.write("    return 0;\n}\n")
    exe = os.path.join(work, "values")
    run(["gcc"] + CFLAGS + [prog, "-o", exe])
    out = {}
    for line in run([exe]).splitlines():
        n, v, _neg = line.split()
        out[n] = int(v)
    return [(n, out[n]) for n in kept]


def functions(work):
    aux = os.path.join(work, "aux.txt")
    src = os.path.join(work, "api.c")
    run(["gcc"] + CFLAGS + ["-c", src, "-o", os.devnull, "-aux-info", aux])
    protos = []
    with open(aux) as f:
        for line in f:
            m = re.match(r"/\* (\S+):\d+:[A-Z]+ \*/ (.*;)$", line.strip())
            if m and public_file(m.group(1)) and re.search(r"\bkui_\w+\s*\(", m.group(2)):
                protos.append(m.group(2))
    return sorted(set(protos))


def typedefs(text):
    out = []
    for stmt in re.findall(r"^typedef[^;{]*;", text, re.M):
        out.append(" ".join(stmt.split()))
    return out


def struct_names(text):
    return sorted(set(re.findall(r"\bstruct (kui_\w+) \{", text)))


def struct_layouts(work, names):
    src = os.path.join(work, "api.c")
    obj = os.path.join(work, "api.o")
    with open(src, "w") as f:
        f.write('#include "kui/kui.h"\n')
        for n in names:
            f.write("struct %s *p_%s;\n" % (n, n))
    run(["gcc"] + CFLAGS + ["-g", "-c", src, "-o", obj])
    cmds = os.path.join(work, "cmds.gdb")
    with open(cmds, "w") as f:
        for n in names:
            f.write("ptype /o struct %s\n" % n)
    out = run(["gdb", "-batch", "-x", cmds, obj])
    # ptype /o prints a nested struct inline, its own fields and size
    # included, and closes it with "} name;": only depth 1 is a field of
    # the struct being read.
    layouts, cur, depth, pending = {}, None, 0, None
    for line in out.splitlines():
        m = re.search(r"type = struct (kui_\w+) \{", line)
        if m:
            cur, depth = m.group(1), 1
            layouts[cur] = {"fields": []}
            continue
        if cur is None:
            continue
        m = re.search(r"total size \(bytes\):\s+(\d+)", line)
        if m:
            if depth == 1:
                layouts[cur]["size"] = int(m.group(1))
            continue
        m = re.match(r"/\*\s+(\d+)\s+\|\s+(\d+) \*/\s+(.*?)\s*\{$", line)
        if m:
            if depth == 1:
                pending = (int(m.group(1)), int(m.group(2)), m.group(3))
            depth += 1
            continue
        m = re.match(r"\s*\}\s*(\w*)(\[\d+\])*;?$", line)
        if m:
            depth -= 1
            if depth == 1 and pending:
                decl = "%s %s%s" % (pending[2], m.group(1), m.group(2) or "")
                layouts[cur]["fields"].append((pending[0], pending[1], decl))
                pending = None
            if depth == 0:
                cur = None
            continue
        m = re.match(r"/\*\s+(\d+)\s+\|\s+(\d+) \*/\s+(.*);$", line)
        if m and depth == 1:
            layouts[cur]["fields"].append((int(m.group(1)), int(m.group(2)), m.group(3)))
        elif re.match(r"/\*\s+\d+:\s*\d+", line):
            sys.exit("kui_api_freeze: a bit-field in struct %s: not handled" % cur)
    return layouts


def field_type(decl):
    """(name, type for __typeof__ comparison, is_array)."""
    m = re.match(r"(.*)\(\*(\w+)\)(\(.*\))$", decl)
    if m:
        return m.group(2), "%s(*)%s" % (m.group(1), m.group(3)), False
    m = re.match(r"(.*?)\s*\b(\w+)((\[\d+\])+)$", decl)
    if m:
        return m.group(2), m.group(1).strip(), True
    m = re.match(r"(.*?)\s*\b(\w+)$", decl)
    if not m:
        sys.exit("kui_api_freeze: can't read field %r" % decl)
    return m.group(2), m.group(1).strip(), False


def embedded(decl):
    """The kui struct a field holds by value (not through a pointer), or None."""
    m = re.match(r"(?:const\s+)?struct (kui_\w+) \w+(\[\d+\])*$", decl)
    return m.group(1) if m else None


def counted_arrays(text, struct):
    """The fields of `struct` whose array is sized by a *_COUNT."""
    m = re.search(r"\bstruct %s \{(.*?)\n\};" % struct, header_source(), re.S)
    if not m:
        return set()
    return set(re.findall(r"(\w+)\[\w*_COUNT\]", m.group(1)))


_SOURCE = None


def header_source():
    global _SOURCE
    if _SOURCE is None:
        _SOURCE = "".join(open(os.path.join(ROOT, p)).read() for p in PUBLIC)
    return _SOURCE


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with tempfile.TemporaryDirectory() as work:
        defines, text = preprocessed(work)
        consts = values(work, sorted(set(defines + enumerators(text))))
        protos = functions(work)
        tdefs = typedefs(text)
        names = struct_names(text)
        layouts = struct_layouts(work, names)

    o = []
    o.append("/*\n * kui_api_1_0.c - the frozen record of Kovalen UI's C interface, 1.0.\n"
             " *\n * Written once by tools/kui_api_freeze.py when the owner froze the API\n"
             " * (23 December 2026) and never rewritten for a 1.x change: an addition\n"
             " * needs no change here, and anything that fails here is a change the\n"
             " * freeze forbids (docs/TOOLKIT.md section 7, rule 8). Compiled by the\n"
             " * host check kui_api_test (make kui-host-test).\n */\n")
    o.append('#include "kui/kui.h"\n')
    o.append("#define FROZEN(cond, what) _Static_assert(cond, \"kui API 1.0 changed: \" what)\n")
    o.append("#define SAME_TYPE(a, b) __builtin_types_compatible_p(a, b)\n")
    o.append("\n/* ---- the functions (%d): a changed prototype is a conflicting\n"
             " * declaration ---- */\n" % len(protos))
    o.extend(p + "\n" for p in protos)
    o.append("\n/* ---- the typedefs (%d) ---- */\n" % len(tdefs))
    o.extend(t + "\n" for t in tdefs)
    o.append("\n/* ---- the constants and enumerators (%d); a *_COUNT, KUI_VERSION_MINOR\n"
             " * and a file format's *_VERSION may grow ---- */\n"
             % len(consts))
    for n, v in consts:
        lit = "%dLL" % v if v < 0 else "%dULL" % v
        op = ">=" if (n.endswith("_COUNT") or n == "KUI_VERSION_MINOR"
                      or (n.endswith("_VERSION") and n != "KUI_VERSION")) else "=="
        o.append('FROZEN((long long)(%s) %s (long long)%s, "%s");\n' % (n, op, lit, n))
    o.append("\n/* ---- the structs (%d) ---- */\n" % len(layouts))
    # Which structs may grow: those that start with `size`, those with an
    # array sized by a *_COUNT, and (until nothing changes) those that
    # hold one of these by value, whose fields after it then move.
    growable = {s for s in names
                if (layouts[s]["fields"] and layouts[s]["fields"][0][2] == "uint32_t size")
                or counted_arrays(text, s)}
    changed = True
    while changed:
        changed = False
        for s in names:
            if s not in growable and any(embedded(d) in growable for _, _, d in layouts[s]["fields"]):
                growable.add(s)
                changed = True
    for s in names:
        lay = layouts[s]
        fields = lay["fields"]
        grows = bool(fields) and fields[0][2] == "uint32_t size"
        counted = counted_arrays(text, s)
        holds = not grows and not counted and s in growable
        exact = s not in growable
        o.append("\n/* struct %s: %s */\n" % (s, "may grow at its end (it starts with size)" if grows
                 else "its arrays grow with the tokens" if counted
                 else "holds a struct that may grow: offsets up to it" if holds else "exact"))
        moved = False
        o.append('FROZEN(sizeof(struct %s) %s %d, "sizeof(struct %s)");\n'
                 % (s, "==" if exact else ">=", lay["size"], s))
        for off, size, decl in fields:
            name, typ, is_array = field_type(decl)
            member = "((struct %s *)0)->%s" % (s, name)
            if is_array:
                o.append('FROZEN(SAME_TYPE(__typeof__(%s[0]), %s), "%s.%s");\n'
                         % (member, typ, s, name))
                if name in counted:
                    o.append('FROZEN(sizeof(%s) >= %d, "%s.%s");\n' % (member, size, s, name))
                else:
                    o.append('FROZEN(sizeof(%s) == %d, "%s.%s");\n' % (member, size, s, name))
            else:
                o.append('FROZEN(SAME_TYPE(__typeof__(%s), %s), "%s.%s");\n'
                         % (member, typ, s, name))
            if not counted and not moved:
                o.append('FROZEN(__builtin_offsetof(struct %s, %s) == %d, "%s.%s");\n'
                         % (s, name, off, s, name))
            if embedded(decl) in growable:
                moved = True
    o.append("\nint kui_api_1_0_checked(void);\nint kui_api_1_0_checked(void)\n{\n"
             "    return %d;  /* the number of public functions frozen */\n}\n" % len(protos))
    with open(sys.argv[1], "w") as f:
        f.write("".join(o))
    print("kui_api_freeze: %d functions, %d typedefs, %d constants, %d structs -> %s"
          % (len(protos), len(tdefs), len(consts), len(layouts), sys.argv[1]))


if __name__ == "__main__":
    main()
