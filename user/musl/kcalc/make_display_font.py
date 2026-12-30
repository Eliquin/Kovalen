#!/usr/bin/env python3
"""
make_display_font.py - KCalculator's own fonts (kcalc_font.c).

A copy of the Calculator's script (user/programs/calc/make_display_font.py,
which says why a calculator carries its own big digits). KCalculator's
results hold more than digits - letters (hexadecimal digits, True and
False, an error's title), i, the signs + − × = ≈, the D°M′S marks, ʳ and
ᵍ, ×10's superscript exponent - so its big family, kcalc_font (Inter
SemiBold, 24-48 pixels), holds printable ASCII and those signs. r∠θ's
angle sign, which Inter lacks, is drawn by look.c.

The original's notes follow.

The shared fonts (user/gfx/fonts/) stop at 28 pixels: enough for every
dialog and title bar, too small for a calculator display in a big window.
A whole font at 36-64 pixels would add hundreds of kilobytes to the user
library for one program, so the calculator carries its own - with only
the characters a NUMBER can contain: 0-9 , . - + e (and '?', the
fallback every gfx_font needs). That is about 8 KB per size.

The output is in exactly the format of tools/make_font.py (see that file
for how glyphs are stored), so the gfx library draws it like any other
font. Error messages contain letters, and are always drawn with the
shared fonts (ui.c, draw_display).

Like make_font.py this runs on the build machine with Pillow, and its
output is committed: building Kovalen doesn't need Python or the font.

    python3 user/musl/kcalc/make_display_font.py \\
        /usr/share/fonts/opentype/inter/Inter-SemiBold.otf \\
        /usr/share/fonts/opentype/inter/Inter-Regular.otf \\
        user/musl/kcalc/kcalc_font.c

A second family, kcalc_sans, holds ASCII and the math signs (SYMBOLS) in
Inter Regular for the keys' labels and the expression line: the shared
fonts have Latin-1 only, and adding signs to them would change every
font in the font file and the pictures checked against it.
"""
import sys
from PIL import ImageFont

SIZES = (24, 32, 40, 48)
CHARS = ("".join(chr(c) for c in range(0x20, 0x7f)) +
         "\u2212\u00d7\u2248\u00b0\u2032\u2033\u2070\u00b9\u00b2\u00b3\u2074"
         "\u2075\u2076\u2077\u2078\u2079\u207b\u02b3\u1d4d")
MISSING_PROBE = 0x0378      # unassigned in Unicode: never a real glyph


def render(font, cp):
    mask, offset = font.getmask2(chr(cp), mode="L")
    w, h = mask.size
    pixels = bytes(mask) if w and h else b""
    return w, h, offset, pixels, font.getlength(chr(cp))


def emit(f, path, size, name, chars, family):
    font = ImageFont.truetype(path, size)
    ascent, descent = font.getmetrics()
    missing = render(font, MISSING_PROBE)
    glyphs, data = [], bytearray()
    for cp in sorted(set(ord(c) for c in chars)):
        w, h, (left, top), pixels, advance = render(font, cp)
        if (w, h, pixels) == missing[:2] + (missing[3],):
            sys.exit(f"U+{cp:04X} is not in the font")
        if w > 255 or h > 255 or not (-128 <= left <= 127) or not (-128 <= top <= 127):
            sys.exit(f"glyph U+{cp:04X} too large for the format")
        offset = len(data)
        levels = [(p * 15 + 127) // 255 for p in pixels]
        if len(levels) % 2:
            levels.append(0)
        for i in range(0, len(levels), 2):
            data.append(levels[i] << 4 | levels[i + 1])
        glyphs.append((cp, round(advance * 16), left, top, w, h, offset))

    index = {cp: i for i, (cp, *_rest) in enumerate(glyphs)}
    latin1 = [index.get(cp, 0xFFFF) for cp in range(256)]
    n = f"_{name}_{size}"
    f.write(f"/* ---- {size} pixels: {len(glyphs)} characters ---- */\n\n")
    f.write(f"static const uint8_t bitmaps{n}[{max(len(data), 1)}] = {{\n")
    for i in range(0, len(data), 20):
        f.write("    " + ", ".join(f"0x{b:02x}" for b in data[i:i + 20]) + ",\n")
    f.write("};\n\n")
    f.write(f"static const struct gfx_glyph glyphs{n}[{len(glyphs)}] = {{\n")
    for cp, adv, left, top, w, h, off in glyphs:
        f.write(f"    {{ 0x{cp:04x}, {adv}, {left}, {top}, {w}, {h}, {off} }},\n")
    f.write("};\n\n")
    f.write(f"static const uint16_t latin1{n}[256] = {{\n")
    for i in range(0, 256, 16):
        f.write("    " + ", ".join(f"{v}" if v != 0xFFFF else "NONE"
                                   for v in latin1[i:i + 16]) + ",\n")
    f.write("};\n\n")
    f.write(f"const struct gfx_font {name}_{size} = {{\n"
            f'    .family = "{family}",\n'
            f"    .size = {size},\n"
            f"    .ascent = {ascent},\n"
            f"    .descent = {descent},\n"
            f"    .line_height = {ascent + descent},\n"
            f"    .monospace = false,\n"
            f"    .glyph_count = {len(glyphs)},\n"
            f"    .glyphs = glyphs{n},\n"
            f"    .latin1 = latin1{n},\n"
            f"    .bitmaps = bitmaps{n},\n"
            f"    .bitmaps_size = sizeof bitmaps{n},\n"
            f"    .fallback = {index[ord('?')]},\n"
            f"}};\n\n")


# The math signs the keys and the expression line use, beyond ASCII and
# what the shared fonts have: Greek, roots, the integral, comparisons,
# superscripts and subscripts, primes, the box of an empty slot.
SYMBOLS = ("\u00b0\u00b1\u00b2\u00b3\u00b5\u00b7\u00b9\u00d7\u00f7\u0127"
           "\u02b3\u02e3\u1d4d\u2032\u2033\u2070\u2071\u2074\u2075\u2076\u2077"
           "\u2078\u2079\u207a\u207b\u207f\u2080\u2081\u2082\u2083\u2084\u2085"
           "\u2086\u2087\u2088\u2089\u2093\u2192\u21d4\u2202\u2212\u221a\u221e"
           "\u222b\u2248\u2260\u2264\u2265\u25a1\u0394\u03a0\u03a3\u03a6\u03a9"
           "\u03b1\u03b5\u03b8\u03bc\u03c0\u03c3")
SANS_CHARS = "".join(chr(c) for c in range(0x20, 0x7f)) + SYMBOLS
SANS_SIZES = (11, 13, 15, 17, 19, 22, 26, 30)


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    path, sans_path, out = sys.argv[1], sys.argv[2], sys.argv[3]
    with open(out, "w") as f:
        f.write("/*\n * kcalc_font.c - KCalculator's own fonts: the big result digits\n"
                f" * ({', '.join(map(str, SIZES))} pixels, Inter SemiBold) and the keys' and the\n"
                " * expression's math signs\n"
                f" * ({', '.join(map(str, SANS_SIZES))} pixels, Inter Regular).\n"
                " *\n * GENERATED by user/musl/kcalc/make_display_font.py from Inter -\n * do not edit. Only the characters "
                "KCalculator shows (see the script for why).\n"
                " * This file is a derivative of the font and is under the font's own\n"
                " * license: see fonts/LICENSE-Inter.txt.\n */\n")
        f.write('#include "gfx/font.h"\n#include "kcalc_font.h"\n\n')
        for size in SIZES:
            emit(f, path, size, "kcalc_font", CHARS, "Sans Bold (KCalculator results)")
        for size in SANS_SIZES:
            emit(f, sans_path, size, "kcalc_sans", SANS_CHARS, "Sans (KCalculator signs)")
    print(f"{out}: results {SIZES}, signs {SANS_SIZES}")


if __name__ == "__main__":
    main()
