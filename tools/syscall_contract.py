#!/usr/bin/env python3
"""syscall_contract.py - every system call's documented arguments, checked
against the kernel's handler for it (K1713; docs/APPS-SDK.md 1, "The system
call contract").

    syscall_contract.py check     fails, naming the call, when a call's
                                  documentation and its handler disagree
                                  (run by `make host-tests` and before
                                  a release kernel is linked)
    syscall_contract.py show      the contract: one line per call
    syscall_contract.py show --json
                                  the same, machine-readable

WHY. A program reaches the kernel through registers, and the kernel's
table (proc/syscall.c, syscall_table) hands every handler all five. How
many of them mean something is written only in prose: the call's comment
in abi/syscall.h and the signature lines of its own header. Nothing tied
the prose to the code, and it drifted: SYS_SECURITY was documented with
four arguments while security_syscall takes five (K1710), so a program
written from the text could get a false -EINVAL. This check ties them.

WHERE EACH SIDE COMES FROM.
  The documentation, for call SYS_X:
    * abi/syscall.h: the comment after `SYS_X = n,` starts with the
      argument list in parentheses, "(int handle, void *buffer)", "()" for
      none, "[, flags]" for optional trailing arguments (counted: an
      optional argument is still one the kernel reads). Every call must
      have one, with a plain count: no "..." (say how many).
    * every header in src/abi: a comment line that starts with
      "SYS_X(" (a return type before it is allowed) is a signature line.
      One whose first argument is an operation constant ("SYS_NET(NET_INFO,
      struct net_adapter_info *out, size_t max)") describes one operation:
      it may use fewer registers than the call has, never more. One whose
      first argument is a plain name ("SYS_AUDIO(op, a, b, c, d)") is the
      call's general signature: it must give exactly the call's count.
  The kernel: clang reads proc/syscall.c, takes syscall_table's entries
  by their index and the enum's values (never the text), finds each
  handler's definition in src/, and reads its body's syntax tree. A
  parameter is an ARGUMENT when the body uses it for something: passes it
  on, reads it, converts it. It is NOT when the body only writes
  `(void)p;`, or only compares it with 0 (`p != 0`, `p == 0`, `!p`: the
  "must be 0" refusals of docs/APPS-SDK.md, "Reserved fields and unused
  arguments"). The handler's argument count is the last argument's
  position; the registers after it are REFUSED (compared with 0
  somewhere) or IGNORED.

THE RULE. For every SYS_* with a handler: syscall.h's count == the
handler's count, every general signature line == it, every operation's
signature line <= it. A SYS_* without a handler, a handler without a
SYS_*, a handler clang can't find or read, a comment without an argument
list: each fails too, so the check can't pass by seeing nothing.

WHAT IT DOES NOT CHECK (PLAN.md K1726): each operation's own count
against the branch of the handler that runs it, the pointer arguments'
sizes, and which registers each operation refuses; the contract's
"pointer" flag is read from the documentation ('*' in the argument's
text) and not checked against the kernel.

A mismatch is fixed where it is wrong: the documentation, or the kernel.
A change to what the kernel reads is an interface change (the owner's).
"""
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SYSCALL_H = os.path.join(ROOT, "src", "abi", "syscall.h")
ABI_DIR = os.path.join(ROOT, "src", "abi")
TABLE_C = os.path.join(ROOT, "src", "proc", "syscall.c")
# The kernel's own language settings (GNUmakefile's CFLAGS) as far as the
# syntax tree depends on them; warnings off (the kernel build checks those).
CFLAGS = ["-std=gnu11", "-ffreestanding", "-m64", "-mno-sse", "-mno-mmx",
          "-mno-80387", "-w", "-I", os.path.join(ROOT, "src")]
REGISTERS = 5                       # rdi, rsi, rdx, r10, r8 (abi/syscall.h)

failures = []


def fail(text):
    failures.append(text)


# ---------------------------------------------------------- the compiler --

def clang_decls(path, name_filter):
    """Every top-level declaration whose name contains name_filter, as
    clang's JSON syntax tree (a stream of objects, one per declaration)."""
    cmd = ["clang"] + CFLAGS + ["-fsyntax-only", "-Xclang", "-ast-dump=json",
                                "-Xclang", "-ast-dump-filter=" + name_filter, path]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stderr)
        sys.exit("syscall_contract.py: clang could not read %s" % os.path.relpath(path, ROOT))
    decoder, text, at, out = json.JSONDecoder(), r.stdout, 0, []
    while True:
        while at < len(text) and text[at].isspace():
            at += 1
        if at >= len(text):
            return out
        node, at = decoder.raw_decode(text, at)
        out.append(node)


def walk(node, parents=()):
    yield node, parents
    for child in node.get("inner", ()):
        yield from walk(child, parents + (node,))


def enum_values():
    """{value: name} of enum syscall_number, as the compiler counts them."""
    values = {}
    for decl in clang_decls(SYSCALL_H, "syscall_number"):
        if decl.get("kind") != "EnumDecl" or decl.get("name") != "syscall_number":
            continue
        nxt = 0
        for const in decl.get("inner", ()):
            if const.get("kind") != "EnumConstantDecl":
                continue
            for node, _ in walk(const):
                if node.get("kind") == "ConstantExpr" and "value" in node:
                    nxt = int(node["value"])
                    break
            values[nxt] = const["name"]
            nxt += 1
    if not values:
        sys.exit("syscall_contract.py: enum syscall_number not found in abi/syscall.h")
    return values


def dispatch_table():
    """{index: handler name} of proc/syscall.c's syscall_table."""
    for decl in clang_decls(TABLE_C, "syscall_table"):
        if decl.get("kind") != "VarDecl" or decl.get("name") != "syscall_table":
            continue
        inits = [n for n in decl.get("inner", ()) if n.get("kind") == "InitListExpr"]
        if len(inits) != 1:
            break
        init = inits[0]
        size = re.search(r"\[(\d+)\]", init.get("type", {}).get("qualType", ""))
        entries = init.get("inner")
        if entries is None:
            # With holes in the table (numbers 67-69, 79, 80), clang's JSON
            # gives the filler for them first, then every entry, in
            # "array_filler" instead of "inner".
            entries = init.get("array_filler", [])
            if size and len(entries) == int(size.group(1)) + 1:
                entries = entries[1:]
        if not size or len(entries) != int(size.group(1)):
            sys.exit("syscall_contract.py: syscall_table's %d entries do not match its "
                     "size %s" % (len(entries), size.group(1) if size else "?"))
        table = {}
        for index, entry in enumerate(entries):
            refs = [n for n, _ in walk(entry) if n.get("kind") == "DeclRefExpr"]
            if refs:
                table[index] = refs[0]["referencedDecl"]["name"]
        return table
    sys.exit("syscall_contract.py: syscall_table not found in proc/syscall.c")


# A handler's definition: "int64_t name(" (static or not), or one of the
# kernel's definition macros, "FILE_SYSCALL(name)" without a ';'.
DEF_RES = (r"^(?:static\s+)?int64_t\s+%s\s*\([^;]*$",
           r"^[A-Z][A-Z0-9_]*_SYSCALL\(\s*%s\s*\)\s*\{?\s*$")
_sources = None


def find_definition(name):
    """The kernel source files defining handler `name` (a text search; the
    syntax tree then confirms the definition and reads it)."""
    global _sources
    if _sources is None:
        _sources = []
        for folder, _, files in os.walk(os.path.join(ROOT, "src")):
            for file in sorted(files):
                if file.endswith(".c"):
                    path = os.path.join(folder, file)
                    with open(path, errors="replace") as f:
                        _sources.append((path, f.read()))
    patterns = [re.compile(r % re.escape(name), re.M) for r in DEF_RES]
    return sorted(path for path, text in _sources
                  if name in text and any(p.search(text) for p in patterns))


_decls = {}


def file_decls(path):
    """clang's declarations of `path` whose names contain "sys" (every
    handler's does: sys_*, *_syscall; handler_usage checks), read once."""
    if path not in _decls:
        _decls[path] = clang_decls(path, "sys")
    return _decls[path]


def zero_compare(parents):
    """Is this use only a comparison with 0 (p != 0, p == 0, !p)?"""
    inner = [p for p in parents if p.get("kind") not in ("ImplicitCastExpr", "ParenExpr")]
    if not inner:
        return False
    top = inner[-1]
    if top.get("kind") == "UnaryOperator" and top.get("opcode") == "!":
        return True
    if top.get("kind") == "BinaryOperator" and top.get("opcode") in ("!=", "=="):
        for side in top.get("inner", ()):
            literal = side
            while literal.get("kind") in ("ImplicitCastExpr", "ParenExpr", "CStyleCastExpr"):
                literal = literal["inner"][0]
            if literal.get("kind") == "IntegerLiteral" and int(literal["value"]) == 0:
                return True
    return False


def void_cast(parents):
    inner = [p for p in parents if p.get("kind") not in ("ImplicitCastExpr", "ParenExpr")]
    return bool(inner) and inner[-1].get("kind") == "CStyleCastExpr" and \
        inner[-1].get("castKind") == "ToVoid"


def handler_usage(name, path):
    """(argument count, refused registers) of handler `name` in `path`."""
    decls = file_decls(path) if "sys" in name else clang_decls(path, name)
    for decl in decls:
        if decl.get("kind") != "FunctionDecl" or decl.get("name") != name:
            continue
        params = [n for n in decl.get("inner", ()) if n.get("kind") == "ParmVarDecl"]
        bodies = [n for n in decl.get("inner", ()) if n.get("kind") == "CompoundStmt"]
        if not bodies:
            continue                # a prototype from a header
        if len(params) != REGISTERS:
            fail("%s: handler %s takes %d parameters, the table's type has %d"
                 % (os.path.relpath(path, ROOT), name, len(params), REGISTERS))
            return None
        ids = {p["id"]: i for i, p in enumerate(params)}
        used, zero_checked = set(), set()
        for node, parents in walk(bodies[0]):
            if node.get("kind") != "DeclRefExpr":
                continue
            index = ids.get(node.get("referencedDecl", {}).get("id"))
            if index is None:
                continue
            if void_cast(parents):
                continue
            if zero_compare(parents):
                zero_checked.add(index)
                continue
            used.add(index)
        count = max(used) + 1 if used else 0
        refused = sorted(i + 1 for i in zero_checked if i >= count)
        return count, refused
    fail("%s: no definition of handler %s with a body" % (os.path.relpath(path, ROOT), name))
    return None


# ---------------------------------------------------- the documentation --

def split_top(text):
    """Split an argument list on its top-level commas."""
    parts, depth, held = [], 0, ""
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(held)
            held = ""
        else:
            held += ch
    parts.append(held)
    return [p.strip() for p in parts]


def parse_args(text):
    """[(argument text, optional)] of an argument list's inside. Optional
    trailing arguments are in brackets: "size_t length[, flags]",
    "(a, b[, c, d])"; they count (the kernel reads them)."""
    text = text.strip()
    optional = ""
    depth = 0
    for i, ch in enumerate(text):
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        elif ch == "[" and depth == 0:
            close = text.rfind("]")
            if close < i:
                fail("an argument list's '[' is not closed: (%s)" % text)
                break
            # "type name[SIZE]" (an array) is not an optional part.
            if re.match(r"^\[\s*[A-Z0-9_]*\s*\]$", text[i:close + 1]) and "," not in text[i:close]:
                continue
            optional = text[i + 1:close].strip().lstrip(",").strip()
            text = text[:i].strip()
            break
    out = [(part, False) for part in split_top(text) if part]
    out += [(part, True) for part in split_top(optional) if part]
    return out


def balanced_group(text, start):
    """The text inside the parentheses opening at text[start], or None."""
    depth = 0
    for i in range(start, len(text)):
        if text[i] == "(":
            depth += 1
        elif text[i] == ")":
            depth -= 1
            if depth == 0:
                return text[start + 1:i]
    return None


def comment_text(lines, first, col):
    """A /* */ comment's text from lines[first][col:], lines joined and the
    continuation lines' leading '*' dropped."""
    text, i = lines[first][col:], first
    while "*/" not in text and i + 1 < len(lines):
        i += 1
        text += " " + re.sub(r"^\s*\*(?!/)", "", lines[i])
    return text.split("*/")[0]


ENTRY_RE = re.compile(r"^\s*(SYS_[A-Z0-9_]+)\s*=\s*\d+\s*,\s*/\*")


def syscall_h_docs():
    """{SYS_X: (argument list text, [(arg, optional)])} from abi/syscall.h."""
    lines = open(SYSCALL_H).read().split("\n")
    docs = {}
    for i, line in enumerate(lines):
        m = ENTRY_RE.match(line)
        if not m:
            continue
        text = comment_text(lines, i, m.end()).strip()
        if not text.startswith("("):
            fail("abi/syscall.h: %s's comment does not start with its argument list "
                 "(\"(type name, ...)\", \"()\" for none)" % m.group(1))
            continue
        inside = balanced_group(text, 0)
        if inside is None:
            fail("abi/syscall.h: %s's argument list is not closed" % m.group(1))
            continue
        docs[m.group(1)] = (inside, parse_args(inside))
    return docs


SIG_RE = re.compile(r"^\s*\*\s+(?:int64_t\s+)?(SYS_[A-Z0-9_]+)\(")


def header_signatures():
    """[(header, line, SYS_X, general?, [(arg, optional)])]: every signature
    line in src/abi's headers."""
    out = []
    for file in sorted(os.listdir(ABI_DIR)):
        if not file.endswith(".h"):
            continue
        lines = open(os.path.join(ABI_DIR, file)).read().split("\n")
        for i, line in enumerate(lines):
            m = SIG_RE.match(line)
            if not m:
                continue
            # The list may go on over the next comment lines.
            text, j = line[m.end() - 1:], i
            while balanced_group(text, 0) is None and j + 1 < len(lines) and j < i + 6:
                j += 1
                text += " " + re.sub(r"^\s*\*(?!/)", "", lines[j])
            inside = balanced_group(text, 0)
            if inside is None:
                fail("abi/%s:%d: %s's signature line is not closed" % (file, i + 1, m.group(1)))
                continue
            args = parse_args(inside)
            first = args[0][0] if args else ""
            # A plain lower-case name (op, "uint32_t op") is the general
            # form; an operation constant (NET_INFO) is one operation.
            general = not re.search(r"\b[A-Z][A-Z0-9]*_[A-Z0-9_]+\b", first)
            out.append((file, i + 1, m.group(1), general, args))
    return out


# -------------------------------------------------------- the contract --

def contract():
    values = enum_values()
    table = dispatch_table()
    docs = syscall_h_docs()
    sigs = header_signatures()
    rows = []
    names = {v: k for k, v in values.items()}
    for index, handler in sorted(table.items()):
        if index not in values:
            fail("proc/syscall.c: syscall_table[%d] = %s, but no SYS_* has number %d"
                 % (index, handler, index))
    for file, line, sname, _, _ in sigs:
        if sname not in names:
            fail("abi/%s:%d: signature line for %s, which is not a system call"
                 % (file, line, sname))
    for number, name in sorted(values.items()):
        if name == "SYS_COUNT":
            continue
        handler = table.get(number)
        if handler is None:
            fail("%s (%d) has no handler in proc/syscall.c's syscall_table" % (name, number))
            continue
        if name not in docs:
            if not any(f.startswith("abi/syscall.h: %s" % name) for f in failures):
                fail("abi/syscall.h: %s has no comment with its argument list" % name)
            continue
        text, args = docs[name]
        paths = find_definition(handler)
        if len(paths) != 1:
            fail("%s: handler %s defined in %s" % (name, handler,
                 ", ".join(os.path.relpath(p, ROOT) for p in paths) or "no file in src/"))
            continue
        usage = handler_usage(handler, paths[0])
        if usage is None:
            continue
        kernel, refused = usage
        row = {
            "name": name, "number": number, "handler": handler,
            "source": os.path.relpath(paths[0], ROOT),
            "arguments": [{"text": a, "optional": opt, "pointer": "*" in a} for a, opt in args],
            "documented": len(args), "kernel": kernel,
            "refused_registers": refused,
            "ignored_registers": [r for r in range(kernel + 1, REGISTERS + 1) if r not in refused],
            "signatures": [],
        }
        if any(a.strip() == "..." for a, _ in args):
            fail("abi/syscall.h: %s's argument list says \"...\": give the count "
                 "(the handler reads %d)" % (name, kernel))
        elif len(args) != kernel:
            fail("abi/syscall.h: %s documented with %d argument(s) (%s), its handler %s (%s) "
                 "reads %d" % (name, len(args), text.strip(), handler, row["source"], kernel))
        for file, line, sname, general, sargs in sigs:
            if sname != name:
                continue
            row["signatures"].append({"where": "abi/%s:%d" % (file, line),
                                      "general": general, "count": len(sargs)})
            if general and len(sargs) != kernel:
                fail("abi/%s:%d: %s's signature gives %d argument(s), its handler %s reads %d"
                     % (file, line, name, len(sargs), handler, kernel))
            elif not general and len(sargs) > kernel:
                fail("abi/%s:%d: an operation of %s given %d argument(s), its handler %s "
                     "reads only %d" % (file, line, name, len(sargs), handler, kernel))
        rows.append(row)
    return rows


def main():
    what = sys.argv[1:] or ["check"]
    if what[0] not in ("check", "show"):
        sys.exit(__doc__)
    rows = contract()
    if what[0] == "show":
        if what[1:] == ["--json"]:
            print(json.dumps(rows, indent=1))
        else:
            for r in rows:
                print("%-22s %3d  args %d  refused %-7s %s (%s)" % (
                    r["name"], r["number"], r["kernel"],
                    ",".join(map(str, r["refused_registers"])) or "-",
                    r["handler"], r["source"]))
    for f in failures:
        print("syscall contract: " + f, file=sys.stderr)
    if failures:
        sys.exit("syscall_contract.py: %d mismatch(es) between the system calls' "
                 "documentation and the kernel (K1713)" % len(failures))
    if what[0] == "check":
        print("syscall contract: %d system calls, documentation and handlers agree" % len(rows))


if __name__ == "__main__":
    main()
