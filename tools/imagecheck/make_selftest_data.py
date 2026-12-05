#!/usr/bin/env python3
"""
make_selftest_data.py - the test pictures inside `imgview --selftest`.

    python3 tools/imagecheck/make_selftest_data.py

Writes user/programs/imgview/testdata.c: a dozen tiny PNG, GIF and JPEG
files (a few hundred bytes each, deterministic - the same bytes every
run) and, for each, what a correct decoder makes of it, worked out here
with Pillow (libpng, giflib-like and libjpeg-turbo decoding):

  PNG, GIF  an FNV-1a hash of the exact pixels, premultiplied the way the
            gfx library stores them - the decoder must match bit for bit;
  JPEG      the reference pixels themselves, compared within a tolerance
            (two correct JPEG decoders differ by rounding).

The committed testdata.c is what the self-test uses; run this again only
to change the pictures. Needs Pillow.
"""
import io, os, random, struct, zlib
from PIL import Image, ImageDraw, ImageOps

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(os.path.dirname(os.path.dirname(HERE)), 'user', 'programs', 'imgview',
                   'testdata.c')
rng = random.Random(2026)


def premultiplied(rgba):
    """Straight RGBA bytes -> the gfx library's 0xAARRGGBB words."""
    out = []
    for i in range(0, len(rgba), 4):
        r, g, b, a = rgba[i:i + 4]
        if a != 255:
            def m(c):
                t = c * a + 128
                return (t + (t >> 8)) >> 8
            r, g, b = m(r), m(g), m(b)
        out.append(a << 24 | r << 16 | g << 8 | b)
    return out


def fnv(words):
    h = 0xcbf29ce484222325
    for w in words:
        for k in range(4):
            h ^= (w >> (8 * k)) & 0xFF
            h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


def picture(w, h, mode='RGB', alpha=False):
    im = Image.new('RGBA' if alpha else 'RGB', (w, h))
    d = ImageDraw.Draw(im)
    for y in range(h):
        for x in range(w):
            c = (x * 255 // max(1, w - 1), y * 255 // max(1, h - 1), (x * y * 7) & 255)
            if alpha:
                c = c + ((x * 37 + y * 11) % 256,)
            im.putpixel((x, y), c)
    d.ellipse((w // 4, h // 4, w * 3 // 4, h * 3 // 4), fill=(250, 240, 20, 255) if alpha else (250, 240, 20))
    return im.convert(mode) if mode not in ('RGB', 'RGBA') else im


def save(im, fmt, **kw):
    b = io.BytesIO()
    im.save(b, fmt, **kw)
    return b.getvalue()


# --------------------------------------------------------------- PNG --

def png_chunk(kind, data):
    return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))


def adam7_png(im):
    """An interlaced 8-bit RGB PNG (Pillow can't write those)."""
    w, h = im.size
    px = im.load()
    raw = b''
    passes = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2),
              (0, 1, 1, 2)]
    for x0, y0, dx, dy in passes:
        xs = range(x0, w, dx)
        if not xs:
            continue
        for y in range(y0, h, dy):
            raw += b'\x01'                    # Sub filter
            prev = (0, 0, 0)
            for x in xs:
                c = px[x, y]
                raw += bytes(((c[k] - prev[k]) & 255) for k in range(3))
                prev = c
    ihdr = struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 1)
    return (b'\x89PNG\r\n\x1a\n' + png_chunk(b'IHDR', ihdr) +
            png_chunk(b'IDAT', zlib.compress(raw, 9)) + png_chunk(b'IEND', b''))


def png_cases():
    cases = []
    im = picture(23, 17, alpha=True)
    cases.append(('png rgba 8-bit', save(im, 'PNG'), im.convert('RGBA')))
    pal = picture(19, 13).quantize(16)
    pal.info['transparency'] = 3
    data = save(pal, 'PNG', transparency=3)
    cases.append(('png palette + tRNS', data, Image.open(io.BytesIO(data)).convert('RGBA')))
    one = picture(33, 9).convert('1')
    data = save(one, 'PNG')
    cases.append(('png 1-bit grey', data, Image.open(io.BytesIO(data)).convert('RGBA')))
    grey = picture(15, 11).convert('LA')
    data = save(grey, 'PNG')
    cases.append(('png grey + alpha', data, Image.open(io.BytesIO(data)).convert('RGBA')))
    rgb = picture(21, 14)
    cases.append(('png Adam7 interlaced', adam7_png(rgb), rgb.convert('RGBA')))
    # 16-bit grey: gfx turns v into round(v * 255 / 65535).
    w16, h16 = 12, 7
    vals = [(x * 5000 + y * 3001) % 65536 for y in range(h16) for x in range(w16)]
    raw = b''.join(b'\x00' + b''.join(struct.pack('>H', vals[y * w16 + x]) for x in range(w16))
                   for y in range(h16))
    data = (b'\x89PNG\r\n\x1a\n' + png_chunk(b'IHDR', struct.pack('>IIBBBBB', w16, h16, 16, 0, 0, 0, 0)) +
            png_chunk(b'IDAT', zlib.compress(raw)) + png_chunk(b'IEND', b''))
    g8 = bytes((v * 255 + 32767) // 65535 for v in vals)
    ref = Image.frombytes('L', (w16, h16), g8).convert('RGBA')
    cases.append(('png 16-bit grey', data, ref))
    return cases


# --------------------------------------------------------------- GIF --

def gif_cases():
    cases = []
    still = picture(17, 12).quantize(32)
    data = save(still, 'GIF', interlace=True)
    cases.append(('gif interlaced', data, Image.open(io.BytesIO(data)).convert('RGBA'), []))
    frames = []
    for f in range(3):
        im = Image.new('RGB', (16, 10), (20 + f * 60, 30, 90))
        ImageDraw.Draw(im).rectangle((f * 4, 2, f * 4 + 5, 7), fill=(255, 200, 0))
        frames.append(im.quantize(8))
    data = save(frames[0], 'GIF', save_all=True, append_images=frames[1:], duration=[70, 120, 0],
                loop=2, optimize=False, disposal=1)
    ref = Image.open(io.BytesIO(data))
    composed = []
    for k in range(ref.n_frames):
        ref.seek(k)
        composed.append(ref.convert('RGBA'))
    cases.append(('gif animation', data, composed[0], composed))
    return cases


# -------------------------------------------------------------- JPEG --

def jpeg_cases():
    cases = []
    im = picture(32, 24)
    cases.append(('jpeg baseline 4:2:0', save(im, 'JPEG', quality=90, subsampling=2)))
    im = picture(40, 24)
    cases.append(('jpeg progressive 4:4:4', save(im, 'JPEG', quality=92, subsampling=0,
                                                 progressive=True)))
    im = picture(33, 17).convert('L')
    cases.append(('jpeg greyscale', save(im, 'JPEG', quality=90)))
    im = picture(30, 20)
    ex = Image.Exif()
    ex[0x0112] = 6
    cases.append(('jpeg EXIF orientation 6', save(im, 'JPEG', quality=90, exif=ex.tobytes())))
    im = picture(24, 16).convert('CMYK')
    cases.append(('jpeg CMYK', save(im, 'JPEG', quality=95)))
    im = picture(32, 32)
    cases.append(('jpeg 4:2:2 for scaling', save(im, 'JPEG', quality=90, subsampling=1)))
    out = []
    for name, data in cases:
        ref = Image.open(io.BytesIO(data))
        if ref.mode == 'CMYK':
            # Adobe CMYK as gfx reads it: (255 - c) * (255 - k) / 255 ...
            # Pillow already gives the inverted values Photoshop writes.
            rgba = bytearray()
            for (c, m, y, k) in ref.get_flattened_data():
                def ch(v):
                    t = (255 - v) * (255 - k) + 128
                    return (t + (t >> 8)) >> 8
                rgba += bytes((ch(c), ch(m), ch(y), 255))
            ref = Image.frombytes('RGBA', ref.size, bytes(rgba))
        else:
            ref = ImageOps.exif_transpose(ref).convert('RGBA')
        out.append((name, data, ref))
    return out


# ------------------------------------------------------------ output --

def c_bytes(data):
    lines = []
    for i in range(0, len(data), 18):
        lines.append('    ' + ' '.join('0x%02X,' % b for b in data[i:i + 18]))
    return '\n'.join(lines)


def main():
    parts = ['/*', ' * testdata.c - test pictures for `imgview --selftest` (GENERATED by',
             ' * tools/imagecheck/make_selftest_data.py: do not edit; run it again).', ' *',
             ' * Each picture is a small file and what a correct decoder makes of it:',
             ' * an exact hash for PNG and GIF, reference pixels (RGB) for JPEG.', ' */',
             '#include "selftest.h"', '']
    table = []
    n = 0

    def emit(name, data, ref, kind, frames=()):
        nonlocal n
        n += 1
        parts.append('static const uint8_t file%d[%d] = {\n%s\n};' % (n, len(data), c_bytes(data)))
        refname = 'NULL'
        if kind == 'JPEG':
            rgb = ref.convert('RGB').tobytes()
            parts.append('static const uint8_t ref%d[%d] = {\n%s\n};' % (n, len(rgb), c_bytes(rgb)))
            refname = 'ref%d' % n
        h = fnv(premultiplied(ref.tobytes())) if kind != 'JPEG' else 0
        fh = [fnv(premultiplied(f.tobytes())) for f in frames]
        if fh:
            parts.append('static const uint64_t frames%d[%d] = { %s };' %
                         (n, len(fh), ', '.join('0x%016XULL' % v for v in fh)))
        table.append('    { "%s", file%d, sizeof file%d, %d, %d, TEST_%s, 0x%016XULL, %s, %s, %d },' %
                     (name, n, n, ref.width, ref.height, kind, h, refname,
                      'frames%d' % n if fh else 'NULL', len(fh)))

    for name, data, ref in png_cases():
        emit(name, data, ref, 'EXACT')
    for name, data, ref, frames in gif_cases():
        emit(name, data, ref, 'EXACT', frames)
    for name, data, ref in jpeg_cases():
        emit(name, data, ref, 'JPEG')
    parts.append('')
    parts.append('const struct test_picture test_pictures[] = {')
    parts += table
    parts.append('};')
    parts.append('const size_t test_picture_count = sizeof test_pictures / sizeof test_pictures[0];')
    parts.append('')
    open(OUT, 'w').write('\n'.join(parts))
    print('wrote %s (%d pictures)' % (OUT, n))


main()
