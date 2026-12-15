#!/usr/bin/env python3
"""
make_font.py - draw Kovalen's fonts: the font file, and the built-in fonts.

Kovalen has no font rasteriser of its own (that would be thousands of lines
of curve maths). Instead, each font is drawn ONCE, here on the build
machine, at the sizes the desktop uses, and the result - an anti-aliased
picture of every character - is stored:

  - in ONE font file, res/fonts/fonts.kfp, which the programs load at run
    time from /res/fonts (user/gfx/fontpack.h has the format, user/gfx/
    fonts.c the loader). Every font and size the desktop uses is in it.
  - as C source for the two small fonts that stay compiled into the user
    library (user/gfx/fonts/sans_13.c and mono_14.c), drawn when the font
    file is missing or refused, so the login and secure screens always
    have text.

The results are committed, like the pictures in res/ (make_resources.py),
so building Kovalen does NOT need this script, Python, Pillow or the fonts;
you run it to add a size or a font:

    python3 tools/make_font.py pack OUT.kfp FONTS_DIR
        every font of the standard list (FONTS below) into one font file;
        FONTS_DIR holds Inter-Regular.otf, Inter-SemiBold.otf,
        InterDisplay-Regular.otf and JetBrainsMono-Regular.ttf
    python3 tools/make_font.py display OUT.kfp FONTS_DIR
        the Display file (DISPLAY_FONTS): res/fonts/display.kfp
    python3 tools/make_font.py add PACK.kfp FONTS_DIR STYLE SIZE
        one font of the standard list drawn and put into an existing font
        file (replacing that style and size if there), the others kept
        byte for byte: for adding a font without drawing the others again
        with this machine's FreeType (which would change their pictures)
    python3 tools/make_font.py c FONT_FILE NAME SIZE OUT.c [--mono]
        one font as C source, e.g.
        python3 tools/make_font.py c Inter-Regular.otf sans 13 user/gfx/fonts/sans_13.c
    python3 tools/make_font.py dump FILE.kfp
        what a font file holds

It needs Pillow (pip install pillow), which uses FreeType to draw the
glyphs, with FreeType's hinting and grayscale anti-aliasing. The same
FreeType gives the same pictures: check a new file against the old one
with `dump` (and the host test, make host-tests, which compares every font
with the pictures it had when the fonts were compiled in).

WHAT IS STORED, PER CHARACTER ("glyph")
  - its code point (Unicode number)
  - its ADVANCE: how far the pen moves right after it, in 1/16 pixels, so
    that rounding errors don't add up along a line of text
  - its bitmap: width x height pixels, each a COVERAGE from 0 (background)
    to 15 (fully covered) - 4 bits per pixel, two pixels per byte, rows
    packed one after the other. Partly covered pixels at the edges are what
    makes the text smooth ("anti-aliased").
  - where the bitmap goes: `left` pixels right of the pen, `top` pixels
    below the top of the line

Characters the font doesn't have are left out; the library draws '?' for
them. A character is "missing" if FreeType draws the font's "missing glyph"
box for it (we compare with U+0378, a code point Unicode has never assigned; a
Private Use one is no good: some fonts, Inter among them, put logos there).
"""
import os
import struct
import sys

# Latin-1 (all of Western Europe), typography and the symbols a desktop
# needs (arrows, check mark, close cross, triangles for menus/scrollbars).
UI_CODEPOINTS = (
    list(range(0x20, 0x7F)) + list(range(0xA0, 0x100)) +
    [0x0152, 0x0153, 0x0160, 0x0161, 0x0178, 0x017D, 0x017E,   # Œ œ Š š Ÿ Ž ž
     0x2013, 0x2014, 0x2018, 0x2019, 0x201A, 0x201C, 0x201D, 0x201E,
     0x2020, 0x2021, 0x2022, 0x2026, 0x2030, 0x2039, 0x203A, 0x20AC, 0x2122,
     0x2190, 0x2191, 0x2192, 0x2193, 0x2212, 0x2713, 0x2715, 0x2716,
     0x25B2, 0x25B6, 0x25BC, 0x25C0, 0x25CF, 0x25CB, 0x2630, 0xFFFD])
# A terminal also wants the box-drawing and block characters.
MONO_EXTRA = list(range(0x2500, 0x2580)) + list(range(0x2580, 0x25A0))

MISSING_PROBE = 0x0378      # unassigned in Unicode: never a real glyph

STYLES = {"sans": 0, "sans_bold": 1, "mono": 2, "display": 3}   # enum gfx_font_style
FAMILIES = {"sans": "Sans", "sans_bold": "Sans Bold", "mono": "Mono", "display": "Display"}

# Display: big digits for clocks (the lock screen's): the digits, the
# colon, a space and '?' (every font's fallback) - nothing else, so a
# 120-pixel font costs a few KB.
DISPLAY_CODEPOINTS = [0x20, 0x3A, 0x3F] + list(range(0x30, 0x3A))

# The font file's fonts: (style, source file, sizes). Mono 12, 20 and 24
# are Notepad's zoom steps (gfx_font_exact).
FONTS = [
    ("sans", "Inter-Regular.otf", [11, 13, 16, 20, 28]),
    ("sans_bold", "Inter-SemiBold.otf", [13, 16, 20, 28]),
    ("mono", "JetBrainsMono-Regular.ttf", [12, 14, 16, 20, 24]),
]

# The Display file, res/fonts/display.kfp (its own file: a reader from
# before the Display style refuses a whole file holding a style it doesn't
# know - user/gfx/fontpack.h).
DISPLAY_FONTS = [
    ("display", "InterDisplay-Regular.otf", [120]),     # the lock screen's clock
]

# The font file (user/gfx/fontpack.h).
MAGIC = b"KVFONTS\0"
VERSION = 1
HEADER = struct.Struct("<8sHHHHIIII")           # 32 bytes
ENTRY = struct.Struct("<24sBBHhhhHHHIIII8s")    # 64 bytes
GLYPH = struct.Struct("<IHbbBBHI")              # 16 bytes
NONE = 0xFFFF


def render(font, cp):
    mask, offset = font.getmask2(chr(cp), mode="L")
    w, h = mask.size
    pixels = bytes(mask) if w and h else b""
    return w, h, offset, pixels, font.getlength(chr(cp))


def draw_font(path, name, size, mono):
    """One font at one size, drawn with FreeType: a dict (see write_pack)."""
    from PIL import ImageFont
    font = ImageFont.truetype(path, size)
    ascent, descent = font.getmetrics()

    missing = render(font, MISSING_PROBE)
    if name == "display":
        codepoints = sorted(DISPLAY_CODEPOINTS)
    else:
        codepoints = sorted(set(UI_CODEPOINTS + (MONO_EXTRA if mono else [])))
    glyphs = []
    data = bytearray()
    for cp in codepoints:
        w, h, (left, top), pixels, advance = render(font, cp)
        if cp != 0x20 and cp != 0xA0 and (w, h, pixels) == missing[:2] + (missing[3],):
            continue                                    # not in this font
        if w > 255 or h > 255 or not (-128 <= left <= 127) or not (-128 <= top <= 127):
            sys.exit(f"glyph U+{cp:04X} too large for the format")
        offset = len(data)
        # 4 bits per pixel, rounded; two pixels per byte, first in the high nibble.
        levels = [(p * 15 + 127) // 255 for p in pixels]
        if len(levels) % 2:
            levels.append(0)
        for i in range(0, len(levels), 2):
            data.append(levels[i] << 4 | levels[i + 1])
        glyphs.append((cp, round(advance * 16), left, top, w, h, offset))

    index = {cp: i for i, (cp, *_rest) in enumerate(glyphs)}
    return {
        "name": name, "family": FAMILIES.get(name, name), "style": STYLES[name],
        "size": size, "ascent": ascent, "descent": descent, "mono": mono,
        "glyphs": glyphs, "bitmaps": bytes(data),
        "latin1": [index.get(cp, NONE) for cp in range(256)],
        "fallback": index.get(ord("?"), 0), "source": os.path.basename(path),
    }


def write_pack(fonts, out):
    """The fonts (dicts as draw_font makes) as one font file; its size."""
    blob = pack_bytes(fonts)
    with open(out, "wb") as fh:
        fh.write(blob)
    return len(blob)


def pack_bytes(fonts):
    """The fonts (dicts as draw_font makes) as the bytes of a font file,
    version 1."""
    count = len(fonts)
    data_start = HEADER.size + ENTRY.size * count
    entries = bytearray()
    body = bytearray()

    def place(blob, align):
        while (data_start + len(body)) % align:
            body.append(0)
        at = data_start + len(body)
        body.extend(blob)
        return at

    for f in fonts:
        table = b"".join(GLYPH.pack(cp, adv, left, top, w, h, 0, off)
                         for cp, adv, left, top, w, h, off in f["glyphs"])
        glyphs_at = place(table, 4)
        latin1_at = place(struct.pack("<256H", *f["latin1"]), 2)
        bitmaps_at = place(f["bitmaps"], 1)
        family = f["family"].encode("ascii")
        assert 0 < len(family) < 24
        entries += ENTRY.pack(family.ljust(24, b"\0"), f["style"], 1 if f["mono"] else 0,
                              f["size"], f["ascent"], f["descent"],
                              f["ascent"] + f["descent"], len(f["glyphs"]), f["fallback"], 0,
                              glyphs_at, latin1_at, bitmaps_at, len(f["bitmaps"]), b"\0" * 8)
    while len(body) % 4:
        body.append(0)
    size = data_start + len(body)
    blob = HEADER.pack(MAGIC, VERSION, HEADER.size, ENTRY.size, count, size,
                       HEADER.size, data_start, 0) + entries + body
    assert len(blob) == size
    return blob


def read_pack(path_or_bytes):
    """A font file back into dicts (no checking beyond what unpacking needs:
    the C reader, user/gfx/fontpack.c, is the one that judges files)."""
    blob = path_or_bytes
    if isinstance(path_or_bytes, str):
        with open(path_or_bytes, "rb") as fh:
            blob = fh.read()
    magic, version, _hs, _es, count, _size, directory, _data, _r = HEADER.unpack_from(blob, 0)
    if magic != MAGIC or version != VERSION:
        raise ValueError("not a version 1 font file")
    names = {v: k for k, v in STYLES.items()}
    fonts = []
    for i in range(count):
        (family, style, flags, size, ascent, descent, _lh, glyph_count, fallback, _r0,
         glyphs_at, latin1_at, bitmaps_at, bitmaps_size, _r1) = \
            ENTRY.unpack_from(blob, directory + i * ENTRY.size)
        glyphs = []
        for g in range(glyph_count):
            cp, adv, left, top, w, h, _r2, off = GLYPH.unpack_from(blob, glyphs_at + g * GLYPH.size)
            glyphs.append((cp, adv, left, top, w, h, off))
        fonts.append({
            "name": names.get(style, str(style)), "family": family.rstrip(b"\0").decode(),
            "style": style, "size": size, "ascent": ascent, "descent": descent,
            "mono": bool(flags & 1), "glyphs": glyphs,
            "bitmaps": bytes(blob[bitmaps_at:bitmaps_at + bitmaps_size]),
            "latin1": list(struct.unpack_from("<256H", blob, latin1_at)),
            "fallback": fallback,
        })
    return fonts


def write_c(f, symbol, out):
    """One font as C source for the user library (a built-in font)."""
    data, glyphs, latin1 = f["bitmaps"], f["glyphs"], f["latin1"]
    with open(out, "w") as fh:
        fh.write(f"/*\n * {symbol} - {f['family']}, {f['size']} pixels: {len(glyphs)} characters.\n"
                 f" *\n * GENERATED by tools/make_font.py from {f.get('source', '?')} - do not edit.\n"
                 f" * This file is a derivative of the font and is under the font's own\n"
                 f" * license: see fonts/LICENSE-*.txt.\n */\n")
        fh.write('#include "gfx/font.h"\n\n')
        fh.write(f"static const uint8_t bitmaps[{max(len(data), 1)}] = {{\n")
        for i in range(0, len(data), 20):
            fh.write("    " + ", ".join(f"0x{b:02x}" for b in data[i:i + 20]) + ",\n")
        if not data:
            fh.write("    0\n")
        fh.write("};\n\n")
        fh.write(f"static const struct gfx_glyph glyphs[{len(glyphs)}] = {{\n")
        for cp, adv, left, top, w, h, off in glyphs:
            fh.write(f"    {{ 0x{cp:04x}, {adv}, {left}, {top}, {w}, {h}, {off} }},\n")
        fh.write("};\n\n")
        fh.write("static const uint16_t latin1[256] = {\n")
        for i in range(0, 256, 16):
            fh.write("    " + ", ".join(f"{v}" if v != NONE else "NONE"
                                        for v in latin1[i:i + 16]) + ",\n")
        fh.write("};\n\n")
        fh.write(f"const struct gfx_font {symbol} = {{\n"
                 f'    .family = "{f["family"]}",\n'
                 f"    .size = {f['size']},\n"
                 f"    .ascent = {f['ascent']},\n"
                 f"    .descent = {f['descent']},\n"
                 f"    .line_height = {f['ascent'] + f['descent']},\n"
                 f"    .monospace = {'true' if f['mono'] else 'false'},\n"
                 f"    .glyph_count = {len(glyphs)},\n"
                 f"    .glyphs = glyphs,\n"
                 f"    .latin1 = latin1,\n"
                 f"    .bitmaps = bitmaps,\n"
                 f"    .bitmaps_size = sizeof bitmaps,\n"
                 f"    .fallback = {f['fallback']},\n"
                 f"}};\n")


def describe(f):
    return (f"{f['family']} {f['size']}: {len(f['glyphs'])} glyphs, {len(f['bitmaps'])} bytes "
            f"of bitmaps, ascent {f['ascent']}, descent {f['descent']}")


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if not args:
        sys.exit(__doc__)
    command = args.pop(0)
    if command == "pack" and len(args) == 2:
        out, folder = args
        fonts = [draw_font(os.path.join(folder, source), name, size, name == "mono")
                 for name, source, sizes in FONTS for size in sizes]
        for f in fonts:
            print(describe(f))
        print(f"{out}: {len(fonts)} fonts, {write_pack(fonts, out)} bytes")
    elif command == "c" and len(args) == 4:
        path, name, size, out = args[0], args[1], int(args[2]), args[3]
        f = draw_font(path, name, size, "--mono" in sys.argv)
        write_c(f, f"gfx_font_{name}_{size}", out)
        print(f"{out}: {describe(f)}")
    elif command == "display" and len(args) == 2:
        out, folder = args
        fonts = [draw_font(os.path.join(folder, source), name, size, False)
                 for name, source, sizes in DISPLAY_FONTS for size in sizes]
        for f in fonts:
            print(describe(f))
        print(f"{out}: {len(fonts)} fonts, {write_pack(fonts, out)} bytes")
    elif command == "add" and len(args) == 4:
        out, folder, name, size = args[0], args[1], args[2], int(args[3])
        source = next((src for n, src, sizes in FONTS + DISPLAY_FONTS
                       if n == name and size in sizes), None)
        if source is None:
            sys.exit(f"{name} {size} is not in the standard list (FONTS)")
        fonts = [f for f in read_pack(out) if not (f["name"] == name and f["size"] == size)]
        new = draw_font(os.path.join(folder, source), name, size, name == "mono")
        fonts.append(new)
        fonts.sort(key=lambda f: (f["style"], f["size"]))
        print(describe(new))
        print(f"{out}: {len(fonts)} fonts, {write_pack(fonts, out)} bytes")
    elif command == "dump" and len(args) == 1:
        for f in read_pack(args[0]):
            print(describe(f))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
