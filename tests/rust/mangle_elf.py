#!/usr/bin/env python3
"""mangle_elf.py IN OUT KIND - a copy of a checked program with one thing
wrong, for `make rust-check-test` (user/rust/rust.mk): the check after the
link (tools/rust_check_program.sh) must refuse each.

  dyn     the ELF type made ET_DYN (as a PIE)
  interp  the PT_NOTE program header made PT_INTERP
  wx      the first executable LOAD made writable too (W+X)
  xstack  PT_GNU_STACK made executable (for make csharp-check-test)
  nostack PT_GNU_STACK made a PT_NULL entry (no stack protection stated)
"""
import struct
import sys

PT_NULL, PT_LOAD, PT_INTERP, PT_NOTE = 0, 1, 3, 4
PT_GNU_STACK = 0x6474E551
PF_X, PF_W = 1, 2


def main():
    if len(sys.argv) != 4:
        sys.exit("usage: mangle_elf.py IN OUT dyn|interp|wx|xstack|nostack")
    src, dst, kind = sys.argv[1:4]
    with open(src, "rb") as f:
        data = bytearray(f.read())
    if data[:4] != b"\x7fELF" or data[4] != 2:
        sys.exit("mangle_elf: not a 64-bit ELF file")
    phoff, = struct.unpack_from("<Q", data, 32)
    phentsize, phnum = struct.unpack_from("<HH", data, 54)
    if kind == "dyn":
        struct.pack_into("<H", data, 16, 3)
    elif kind in ("interp", "wx", "xstack", "nostack"):
        for i in range(phnum):
            at = phoff + i * phentsize
            p_type, p_flags = struct.unpack_from("<II", data, at)
            if kind == "interp" and p_type == PT_NOTE:
                struct.pack_into("<I", data, at, PT_INTERP)
                break
            if kind == "wx" and p_type == PT_LOAD and p_flags & PF_X:
                struct.pack_into("<I", data, at + 4, p_flags | PF_W)
                break
            if kind == "xstack" and p_type == PT_GNU_STACK:
                struct.pack_into("<I", data, at + 4, p_flags | PF_X)
                break
            if kind == "nostack" and p_type == PT_GNU_STACK:
                struct.pack_into("<I", data, at, PT_NULL)
                break
        else:
            sys.exit("mangle_elf: no program header to change for " + kind)
    else:
        sys.exit("mangle_elf: unknown kind " + kind)
    with open(dst, "wb") as f:
        f.write(data)


main()
