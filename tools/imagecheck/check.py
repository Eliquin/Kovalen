#!/usr/bin/env python3
"""
check.py - check the gfx picture decoders against Pillow, on the host.

    python3 tools/imagecheck/check.py [WORKDIR] [--fuzz ROUNDS]

Builds tools/imagecheck/host.c together with user/gfx's decoders (with
AddressSanitizer and UndefinedBehaviorSanitizer: any out-of-bounds read
or write, any overflow, stops the run), makes a few hundred test pictures
and compares the decoded pixels:

  PNG  every colour type and bit depth, palettes with tRNS, 16-bit, all
       five filters, Adam7 - written by our own little encoder below (so
       every combination is covered) and checked EXACTLY against values
       computed here; also files Pillow writes, against Pillow.
  JPEG baseline and progressive, 4:4:4, 4:2:2, 4:2:0, 4:1:1, 4:4:0,
       greyscale, CMYK (Adobe), restart markers, EXIF orientation 1-8,
       odd sizes - written by Pillow and ImageMagick, compared with
       Pillow's decoding (libjpeg-turbo) within a small tolerance (two
       correct decoders differ by rounding), and scaled decoding.
  GIF  palettes, transparency, interlacing, animations with all disposal
       methods - written by our own encoder and composed here, EXACTLY.

Then it fuzzes every decoder (flipped bits, cut-off files, garbage).
Needs gcc, python3 with Pillow, and ImageMagick's `convert` (optional).
"""
import os, random, struct, subprocess, sys, zlib, shutil

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
WORK = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else '/tmp/imagecheck'
FUZZ = int(sys.argv[sys.argv.index('--fuzz') + 1]) if '--fuzz' in sys.argv else 3000
os.makedirs(WORK, exist_ok=True)
HOST = os.path.join(WORK, 'host')

from PIL import Image

failures = []
checked = 0


def build():
    srcs = ['tools/imagecheck/host.c'] + ['user/gfx/%s.c' % n for n in
            ('image', 'inflate', 'png', 'jpeg', 'gif', 'exif', 'bmp', 'surface', 'blit')]
    subprocess.check_call(['gcc', '-std=gnu11', '-g', '-O1', '-Wall', '-Wextra', '-Werror',
                           '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
                           '-Iuser', '-Isrc', '-o', HOST] + srcs, cwd=ROOT)


def run_decode(path, shift=0, keep=0, mode='decode', extra=()):
    out = path + '.out'
    r = subprocess.run([HOST, mode, path, out] + ([str(shift), str(keep)] if mode == 'decode' else list(extra)),
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None, r.stdout + r.stderr
    data = open(out, 'rb').read()
    nl = data.index(b'\n')
    w, h, partial = map(int, data[:nl].split())
    return (w, h, partial, data[nl + 1:]), r.stdout


def fail(name, why):
    failures.append('%s: %s' % (name, why))
    print('FAIL', name, why)


def compare(name, got, want_w, want_h, want, tolerance=0, mean_tol=None):
    """want: bytes of straight RGBA."""
    global checked
    checked += 1
    w, h, partial, px = got
    if (w, h) != (want_w, want_h):
        return fail(name, 'size %dx%d, expected %dx%d' % (w, h, want_w, want_h))
    if partial:
        return fail(name, 'reported partial')
    worst = 0
    total = 0
    for i in range(0, len(want), 4):
        a = want[i + 3]
        if a == 0 and px[i + 3] == 0:
            continue
        for k in range(4):
            d = abs(px[i + k] - want[i + k])
            # straight colour of nearly transparent pixels can't be exact
            if k < 3 and a < 255:
                d = max(0, d - (255 // max(a, 1)))
            total += d
            if d > worst:
                worst = d
    mean = total / max(1, len(want))
    if worst > tolerance or (mean_tol is not None and mean > mean_tol):
        fail(name, 'max difference %d (allowed %d), mean %.3f' % (worst, tolerance, mean))


# ------------------------------------------------------------------ PNG --

def png_chunk(kind, data):
    c = struct.pack('>I', len(data)) + kind + data
    return c + struct.pack('>I', zlib.crc32(kind + data) & 0xFFFFFFFF)


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def filter_row(ftype, row, prior, bpp):
    out = bytearray(len(row))
    for i in range(len(row)):
        left = row[i - bpp] if i >= bpp else 0
        up = prior[i] if prior is not None else 0
        corner = prior[i - bpp] if prior is not None and i >= bpp else 0
        pred = [0, left, up, (left + up) >> 1, paeth(left, up, corner)][ftype]
        out[i] = (row[i] - pred) & 0xFF
    return bytes(out)


def pack_row(samples, depth):
    if depth == 8:
        return bytes(samples)
    if depth == 16:
        return b''.join(struct.pack('>H', s) for s in samples)
    out = bytearray()
    per = 8 // depth
    for i in range(0, len(samples), per):
        b = 0
        for k in range(per):
            v = samples[i + k] if i + k < len(samples) else 0
            b |= v << (8 - depth * (k + 1))
        out.append(b)
    return bytes(out)


ADAM7 = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]


def make_png(w, h, ctype, depth, pixels, interlace, rng, palette=None, trns=None, chunked=False):
    """pixels: list of rows, each a list of sample tuples."""
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    bpp = max(1, depth * channels // 8)
    raw = bytearray()
    passes = ADAM7 if interlace else [(0, 0, 1, 1)]
    for (x0, y0, dx, dy) in passes:
        prior = None
        for y in range(y0, h, dy):
            if x0 >= w:
                break
            samples = []
            for x in range(x0, w, dx):
                samples.extend(pixels[y][x])
            row = pack_row(samples, depth)
            f = rng.randrange(5)
            raw.append(f)
            raw += filter_row(f, row, prior, bpp)
            prior = row
    out = b'\x89PNG\r\n\x1a\n'
    out += png_chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, depth, ctype, 0, 0, interlace))
    if palette:
        out += png_chunk(b'PLTE', b''.join(bytes(c) for c in palette))
    if trns is not None:
        out += png_chunk(b'tRNS', trns)
    out += png_chunk(b'tEXt', b'Comment\x00made by check.py')
    z = zlib.compress(bytes(raw), rng.choice([0, 1, 6, 9]))
    if chunked:
        for i in range(0, len(z), 37):
            out += png_chunk(b'IDAT', z[i:i + 37])
    else:
        out += png_chunk(b'IDAT', z)
    out += png_chunk(b'IEND', b'')
    return out


def to8(v, depth):
    if depth == 16:
        return (v * 255 + 32767) // 65535
    return v * 255 // ((1 << depth) - 1)


def png_tests():
    rng = random.Random(1)
    n = 0
    for ctype, depths in ((0, (1, 2, 4, 8, 16)), (2, (8, 16)), (3, (1, 2, 4, 8)), (4, (8, 16)), (6, (8, 16))):
        for depth in depths:
            for interlace in (0, 1):
                for (w, h) in ((1, 1), (3, 2), (17, 13), (33, 9)):
                    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
                    maxv = (1 << depth) - 1
                    palette = trns = None
                    if ctype == 3:
                        count = rng.randint(1, 1 << depth)
                        palette = [(rng.randrange(256), rng.randrange(256), rng.randrange(256)) for _ in range(count)]
                        maxv = count - 1
                        if rng.random() < 0.6:
                            trns = bytes(rng.randrange(256) for _ in range(rng.randint(1, count)))
                    pixels = [[tuple(rng.randint(0, maxv) for _ in range(channels)) for x in range(w)] for y in range(h)]
                    if ctype in (0, 2) and rng.random() < 0.5:
                        key = pixels[0][0]
                        trns = b''.join(struct.pack('>H', s) for s in key)
                    data = make_png(w, h, ctype, depth, pixels, interlace, rng, palette, trns, chunked=rng.random() < 0.3)
                    want = bytearray()
                    for y in range(h):
                        for x in range(w):
                            s = pixels[y][x]
                            if ctype == 0:
                                g = to8(s[0], depth)
                                a = 0 if trns is not None and struct.pack('>H', s[0]) == trns else 255
                                want += bytes((g, g, g, a))
                            elif ctype == 2:
                                a = 0 if trns is not None and b''.join(struct.pack('>H', v) for v in s) == trns else 255
                                want += bytes((to8(s[0], depth), to8(s[1], depth), to8(s[2], depth), a))
                            elif ctype == 3:
                                r, g, b = palette[s[0]]
                                a = trns[s[0]] if trns is not None and s[0] < len(trns) else 255
                                want += bytes((r, g, b, a))
                            elif ctype == 4:
                                g = to8(s[0], depth)
                                want += bytes((g, g, g, to8(s[1], depth)))
                            else:
                                want += bytes(to8(v, depth) for v in s)
                    # the decoder keeps colour premultiplied: compare what survives
                    name = 'png_c%d_d%d_i%d_%dx%d' % (ctype, depth, interlace, w, h)
                    path = os.path.join(WORK, name + '.png')
                    open(path, 'wb').write(data)
                    got, msg = run_decode(path)
                    if got is None:
                        fail(name, msg)
                    else:
                        compare(name, got, w, h, premul_roundtrip(want))
                    n += 1
    # Pillow-written PNGs, against Pillow
    for mode in ('RGB', 'RGBA', 'L', 'LA', 'P', '1', 'I;16'):
        for size in ((64, 48), (257, 3)):
            im = noise_image(size, mode, rng)
            name = 'pil_png_%s_%dx%d' % (mode.replace(';', ''), size[0], size[1])
            path = os.path.join(WORK, name + '.png')
            im.save(path, optimize=rng.random() < 0.5)
            ref = Image.open(path)
            if mode == 'I;16':
                # Pillow clips 16-bit to 8 bits; compute the rounding ourselves
                vals = list(ref.get_flattened_data())
                want = bytearray()
                for v in vals:
                    g = (v * 255 + 32767) // 65535
                    want += bytes((g, g, g, 255))
            else:
                want = ref.convert('RGBA').tobytes()
            got, msg = run_decode(path)
            if got is None:
                fail(name, msg)
            else:
                compare(name, got, size[0], size[1], premul_roundtrip(want))
            n += 1
    print('PNG: %d pictures' % n)


def premul_roundtrip(rgba):
    """What a straight RGBA value becomes after premultiplying (as gfx
    does) and dividing back (as host.c does)."""
    out = bytearray(rgba)
    for i in range(0, len(out), 4):
        a = out[i + 3]
        if a == 255:
            continue
        for k in range(3):
            if a == 0:
                out[i + k] = 0
                continue
            t = out[i + k] * a + 128
            p = (t + (t >> 8)) >> 8
            out[i + k] = min(255, (p * 255 + a // 2) // a)
    return bytes(out)


def noise_image(size, mode, rng):
    w, h = size
    base = Image.new('RGB', size)
    px = []
    for y in range(h):
        for x in range(w):
            px.append(((x * 7 + rng.randrange(40)) & 255, (y * 5 + rng.randrange(40)) & 255, rng.randrange(256)))
    base.putdata(px)
    if mode == 'RGBA':
        a = Image.new('L', size)
        a.putdata([rng.randrange(256) for _ in range(w * h)])
        base.putalpha(a)
        return base
    if mode == 'LA':
        im = base.convert('L')
        a = Image.new('L', size)
        a.putdata([rng.randrange(256) for _ in range(w * h)])
        return Image.merge('LA', (im, a))
    if mode == 'P':
        return base.quantize(37)
    if mode == 'I;16':
        im = Image.new('I;16', size)
        im.putdata([rng.randrange(65536) for _ in range(w * h)])
        return im
    return base.convert(mode)


# ----------------------------------------------------------------- JPEG --

def smooth_image(w, h, rng, mode='RGB', soft=False):
    """A picture with gradients and a few shapes; `soft` makes it like a
    photo (blurred: no detail finer than a few pixels)."""
    from PIL import ImageDraw, ImageFilter
    im = Image.new('RGB', (w, h))
    px = []
    for y in range(h):
        for x in range(w):
            px.append((int(255 * x / max(1, w - 1)), int(255 * y / max(1, h - 1)),
                       (x + y) * 2 % 256 if soft else (x * y) % 256))
    im.putdata(px)
    d = ImageDraw.Draw(im)
    for _ in range(6):
        x0, y0 = rng.randrange(w), rng.randrange(h)
        d.ellipse((x0, y0, x0 + rng.randrange(1, w + 1), y0 + rng.randrange(1, h + 1)),
                  fill=(rng.randrange(256), rng.randrange(256), rng.randrange(256)))
    if soft:
        im = im.filter(ImageFilter.GaussianBlur(3))
    return im.convert(mode)


def jpeg_tests():
    rng = random.Random(2)
    n = 0
    cases = []
    for (w, h) in ((8, 8), (16, 16), (1, 1), (13, 7), (67, 45), (200, 131)):
        for sub in (0, 1, 2):
            for prog in (False, True):
                cases.append((w, h, sub, prog, 'RGB', 90))
    cases += [(64, 40, 2, False, 'L', 85), (37, 29, 2, True, 'L', 85), (64, 40, 0, False, 'CMYK', 92),
              (51, 33, 2, True, 'CMYK', 92), (300, 200, 2, True, 'RGB', 30), (300, 200, 0, False, 'RGB', 100)]
    for (w, h, sub, prog, mode, q) in cases:
        im = smooth_image(w, h, rng, mode)
        name = 'jpg_%s_%dx%d_s%d_p%d_q%d' % (mode, w, h, sub, prog, q)
        path = os.path.join(WORK, name + '.jpg')
        kw = dict(quality=q, progressive=prog)
        if mode != 'L':
            kw['subsampling'] = sub
        im.save(path, **kw)
        check_jpeg(name, path)
        n += 1
    # restart markers
    for prog in (False, True):
        im = smooth_image(120, 90, rng)
        name = 'jpg_restart_p%d' % prog
        path = os.path.join(WORK, name + '.jpg')
        im.save(path, quality=88, progressive=prog, restart_marker_blocks=3)
        check_jpeg(name, path)
        n += 1
    # odd sampling factors, from ImageMagick
    if shutil.which('convert'):
        src = os.path.join(WORK, 'src.png')
        smooth_image(150, 97, rng).save(src)
        for factors in ('4x1,1x1,1x1', '1x2,1x1,1x1', '2x2,1x2,1x1', '1x1,1x1,1x1', '2x1,1x1,1x1', '4x2,1x1,1x1',
                        '3x1,1x1,1x1'):
            for interlace in ('None', 'Plane'):
                name = 'jpg_im_%s_%s' % (factors.replace(',', '_'), interlace)
                path = os.path.join(WORK, name + '.jpg')
                r = subprocess.run(['convert', src, '-sampling-factor', factors, '-interlace', interlace,
                                    '-define', 'jpeg:restart-interval=2', '-quality', '87', path],
                                   capture_output=True)
                if r.returncode != 0:
                    continue
                odd = factors.split(',')[0] in ('4x1', '4x2', '3x1')
                check_jpeg(name, path, tolerance=110 if odd else 10, mean_tol=4.0 if odd else 1.2)
                n += 1
    # EXIF orientation
    from PIL import ImageOps
    for o in range(1, 9):
        im = smooth_image(40, 24, rng)
        exif = Image.Exif()
        exif[0x0112] = o
        exif[0x010F] = 'TestMake'
        exif[0x0110] = 'Model X'
        name = 'jpg_orient%d' % o
        path = os.path.join(WORK, name + '.jpg')
        im.save(path, quality=95, exif=exif.tobytes())
        ref = ImageOps.exif_transpose(Image.open(path)).convert('RGBA')
        got, msg = run_decode(path)
        if got is None:
            fail(name, msg)
        else:
            compare(name, got, ref.width, ref.height, ref.tobytes(), tolerance=8, mean_tol=1.5)
        n += 1
    # scaled decoding: against libjpeg's own scaled decode (Pillow's draft)
    for shift in (1, 2, 3):
        for prog in (False, True):
            for sub in (0, 2):
                im = smooth_image(160, 120, rng, soft=True)
                name = 'jpg_scale%d_p%d_s%d' % (shift, prog, sub)
                path = os.path.join(WORK, name + '.jpg')
                im.save(path, quality=90, progressive=prog, subsampling=sub)
                want_w, want_h = (160 + (1 << shift) - 1) >> shift, (120 + (1 << shift) - 1) >> shift
                ref = Image.open(path)
                ref.draft('RGB', (want_w, want_h))
                small = ref.convert('RGBA')
                got, msg = run_decode(path, shift)
                if got is None:
                    fail(name, msg)
                else:
                    compare(name, got, want_w, want_h, small.tobytes(), tolerance=24, mean_tol=2.0)
                n += 1
    print('JPEG: %d pictures' % n)


def check_jpeg(name, path, tolerance=10, mean_tol=1.2):
    ref = Image.open(path)
    want = ref.convert('RGBA') if ref.mode != 'CMYK' else cmyk_to_rgba(ref)
    got, msg = run_decode(path, 0, 1)
    if got is None:
        return fail(name, msg)
    compare(name, got, want.width, want.height, want.tobytes(), tolerance=tolerance, mean_tol=mean_tol)


def cmyk_to_rgba(im):
    out = bytearray()
    for (c, m, y, k) in im.get_flattened_data():
        def ch(v):
            t = (255 - v) * (255 - k) + 128
            return (t + (t >> 8)) >> 8
        out += bytes((ch(c), ch(m), ch(y), 255))
    return Image.frombytes('RGBA', im.size, bytes(out))


# ------------------------------------------------------------------ GIF --

def lzw_encode(indexes, min_size, rng):
    clear, end = 1 << min_size, (1 << min_size) + 1
    size = min_size + 1
    codes = []
    table = {}
    nxt = end + 1
    codes.append((clear, size))
    cur = None
    for v in indexes:
        if cur is None:
            cur = (v,)
            continue
        if cur + (v,) in table:
            cur = cur + (v,)
            continue
        codes.append((table[cur] if len(cur) > 1 else cur[0], size))
        if nxt < 4096:
            table[cur + (v,)] = nxt
            nxt += 1
            if nxt > (1 << size) and size < 12:
                size += 1
        elif rng.random() < 0.5:
            codes.append((clear, size))
            table = {}
            nxt = end + 1
            size = min_size + 1
        cur = (v,)
    if cur is not None:
        codes.append((table[cur] if len(cur) > 1 else cur[0], size))
    codes.append((end, size))
    bits = 0
    nbits = 0
    out = bytearray()
    for (c, s) in codes:
        bits |= c << nbits
        nbits += s
        while nbits >= 8:
            out.append(bits & 255)
            bits >>= 8
            nbits -= 8
    if nbits:
        out.append(bits & 255)
    return bytes(out)


def sub_blocks(data, rng):
    out = bytearray()
    i = 0
    while i < len(data):
        n = rng.randint(1, 255)
        out.append(len(data[i:i + n]))
        out += data[i:i + n]
        i += n
    out.append(0)
    return bytes(out)


def make_gif(w, h, frames, rng, global_palette, loops=0):
    """frames: dicts with rect, indexes (rows), palette (or None), transparent,
    disposal, delay, interlace."""
    bits = max(1, (len(global_palette) - 1).bit_length())
    out = bytearray(b'GIF89a' + struct.pack('<HH', w, h))
    out += bytes((0x80 | (bits - 1), 0, 0))
    for c in global_palette + [(0, 0, 0)] * ((1 << bits) - len(global_palette)):
        out += bytes(c)
    out += b'\x21\xff\x0bNETSCAPE2.0\x03\x01' + struct.pack('<H', loops) + b'\x00'
    for f in frames:
        packed = (f['disposal'] << 2) | (1 if f['transparent'] is not None else 0)
        out += b'\x21\xf9\x04' + bytes((packed,)) + struct.pack('<H', f['delay']) + \
               bytes((f['transparent'] or 0, 0))
        x, y, fw, fh = f['rect']
        pal = f['palette']
        lbits = max(1, (len(pal) - 1).bit_length()) if pal else 0
        packed = (0x80 | (lbits - 1) if pal else 0) | (0x40 if f['interlace'] else 0)
        out += b'\x2c' + struct.pack('<HHHHB', x, y, fw, fh, packed)
        if pal:
            for c in pal + [(0, 0, 0)] * ((1 << lbits) - len(pal)):
                out += bytes(c)
        rows = f['indexes']
        order = list(range(fh))
        if f['interlace']:
            order = list(range(0, fh, 8)) + list(range(4, fh, 8)) + list(range(2, fh, 4)) + list(range(1, fh, 2))
        flat = [v for r in order for v in rows[r]]
        min_size = max(2, lbits if pal else bits)
        out += bytes((min_size,)) + sub_blocks(lzw_encode(flat, min_size, rng), rng)
    out += b'\x3b'
    return bytes(out)


def gif_tests():
    rng = random.Random(3)
    n = 0
    for case in range(40):
        w, h = rng.randint(1, 40), rng.randint(1, 30)
        gpal = [(rng.randrange(256), rng.randrange(256), rng.randrange(256)) for _ in range(rng.randint(2, 256))]
        frames = []
        nframes = 1 if case < 10 else rng.randint(2, 6)
        for i in range(nframes):
            if i == 0 and case % 2 == 0:
                rect = (0, 0, w, h)
            else:
                fx, fy = rng.randrange(w), rng.randrange(h)
                rect = (fx, fy, rng.randint(1, w - fx), rng.randint(1, h - fy))
            pal = None
            if rng.random() < 0.3:
                pal = [(rng.randrange(256), rng.randrange(256), rng.randrange(256)) for _ in range(rng.randint(2, 64))]
            count = len(pal or gpal)
            idx = [[rng.randrange(count) for _ in range(rect[2])] for _ in range(rect[3])]
            frames.append(dict(rect=rect, indexes=idx, palette=pal,
                               transparent=rng.randrange(count) if rng.random() < 0.5 else None,
                               disposal=rng.choice([0, 1, 2, 3]), delay=rng.choice([0, 1, 5, 10, 50]),
                               interlace=rng.random() < 0.4))
        data = make_gif(w, h, frames, rng, gpal, loops=case % 3)
        name = 'gif_%d' % case
        path = os.path.join(WORK, name + '.gif')
        open(path, 'wb').write(data)
        # Compose here, as browsers do.
        canvas = [[(0, 0, 0, 0)] * w for _ in range(h)]
        expected = []
        prev_disposal, prev_rect, saved = 0, None, None
        for f in frames:
            if prev_disposal == 2:
                x, y, fw, fh = prev_rect
                for yy in range(y, min(h, y + fh)):
                    for xx in range(x, min(w, x + fw)):
                        canvas[yy][xx] = (0, 0, 0, 0)
            elif prev_disposal == 3 and saved is not None:
                x, y, fw, fh = prev_rect
                for yy in range(y, min(h, y + fh)):
                    for xx in range(x, min(w, x + fw)):
                        canvas[yy][xx] = saved[yy][xx]
            if f['disposal'] == 3:
                saved = [row[:] for row in canvas]
            pal = f['palette'] or gpal
            x, y, fw, fh = f['rect']
            for yy in range(fh):
                for xx in range(fw):
                    v = f['indexes'][yy][xx]
                    if v == f['transparent'] or y + yy >= h or x + xx >= w:
                        continue
                    canvas[y + yy][x + xx] = pal[v] + (255,)
            expected.append((max(f['delay'] * 10, 0) if f['delay'] >= 2 else 100,
                             b''.join(bytes(p) for row in canvas for p in row)))
            prev_disposal, prev_rect = f['disposal'], f['rect']
        r = subprocess.run([HOST, 'frames', path, path + '.out'], capture_output=True, text=True)
        global checked
        if r.returncode != 0:
            fail(name, r.stdout + r.stderr)
            continue
        data = open(path + '.out', 'rb').read()
        nl = data.index(b'\n')
        gw, gh, count, loops = map(int, data[:nl].split())
        pos = nl + 1
        if (gw, gh, count) != (w, h, len(frames)) or loops != case % 3:
            fail(name, 'header %r' % ((gw, gh, count, loops),))
            continue
        for i, (delay, want) in enumerate(expected):
            nl = data.index(b'\n', pos)
            d = int(data[pos:nl])
            px = data[nl + 1:nl + 1 + w * h * 4]
            pos = nl + 1 + w * h * 4
            checked += 1
            if d != delay:
                fail(name, 'frame %d delay %d, expected %d' % (i, d, delay))
            if px != want:
                fail(name, 'frame %d pixels differ' % i)
        # and the first frame through gfx_image_decode
        got, msg = run_decode(path)
        if got is None:
            fail(name, msg)
        else:
            compare(name + '_first', got, w, h, expected[0][1])
        n += 1
    # Pillow-written GIFs: first frame
    for size in ((50, 30), (7, 99)):
        im = noise_image(size, 'P', rng)
        name = 'pil_gif_%dx%d' % size
        path = os.path.join(WORK, name + '.gif')
        im.save(path)
        ref = Image.open(path).convert('RGBA')
        got, msg = run_decode(path)
        if got is None:
            fail(name, msg)
        else:
            compare(name, got, size[0], size[1], ref.tobytes())
        n += 1
    print('GIF: %d pictures' % n)


# ----------------------------------------------------------- EXIF, misc --

def exif_tests():
    global checked
    rng = random.Random(4)
    im = smooth_image(32, 16, rng)
    exif = Image.Exif()
    exif[0x010F] = 'Canon'
    exif[0x0110] = 'Canon EOS 80D'
    exif[0x0112] = 6
    exif[0x0131] = 'check.py'
    from PIL.TiffImagePlugin import IFDRational as R
    ifd = exif.get_ifd(0x8769)
    ifd[0x829A] = R(1, 250)
    ifd[0x829D] = R(28, 10)
    ifd[0x8827] = 400
    ifd[0x9003] = '2024:06:01 14:03:22'
    ifd[0x920A] = R(50, 1)
    ifd[0xA405] = 80
    gps = exif.get_ifd(0x8825)
    gps[1] = 'S'
    gps[2] = (R(33, 1), R(51, 1), R(3540, 100))
    gps[3] = 'E'
    gps[4] = (R(151, 1), R(12, 1), R(3000, 100))
    gps[5] = b'\x00'
    gps[6] = R(5800, 100)
    path = os.path.join(WORK, 'exif.jpg')
    im.save(path, exif=exif.tobytes())
    out = subprocess.run([HOST, 'exif', path], capture_output=True, text=True).stdout.strip()
    f = out.split('|')
    checked += 1
    want = ['1', '6', 'Canon', 'Canon EOS 80D', 'check.py', '2024:06:01 14:03:22', '1/250', '14/5', '50/1',
            '80', '400']
    # 33 deg 51' 35.4" S = -33.859833 deg; 151 deg 12' 30" E = 151.208333 deg
    if f[:11] != want or f[12] != '1' or abs(int(f[13]) + 338598333) > 2 or abs(int(f[14]) - 1512083333) > 2 \
            or f[15] != '1' or f[16] != '5800':
        fail('exif', out)
    print('EXIF: 1 picture')


def thumb_tests():
    global checked
    rng = random.Random(5)
    im = smooth_image(400, 300, rng, soft=True)
    for ext in ('jpg', 'png'):
        path = os.path.join(WORK, 'thumb.' + ext)
        im.save(path)
        got, msg = run_decode(path, mode='thumb', extra=('100', '100'))
        checked += 1
        if got is None or got[:2] != (100, 75):
            fail('thumb_' + ext, msg if got is None else 'size %r' % (got[:2],))
            continue
        ref = Image.open(path).convert('RGBA').resize((100, 75), Image.BOX)
        compare('thumb_' + ext, got, 100, 75, ref.tobytes(), tolerance=40, mean_tol=3)
    print('thumbnails: 2')


def fuzz_tests():
    seeds = [p for p in sorted(os.listdir(WORK)) if p.endswith(('.png', '.jpg', '.gif')) and 'src' not in p]
    pick = random.Random(6)
    pick.shuffle(seeds)
    seeds = seeds[:40] + ['jpg_restart_p1.jpg', 'gif_20.gif', 'png_c3_d2_i1_17x13.png']
    per = max(10, FUZZ // len(seeds))
    for i, s in enumerate(seeds):
        r = subprocess.run([HOST, 'fuzz', os.path.join(WORK, s), str(per), str(i + 1)], capture_output=True,
                           text=True, timeout=600)
        if r.returncode != 0:
            fail('fuzz ' + s, r.stdout[-500:] + r.stderr[-3000:])
        r = subprocess.run([HOST, 'oom', os.path.join(WORK, s)], capture_output=True, text=True, timeout=600)
        if r.returncode != 0:
            fail('oom ' + s, r.stderr[-3000:])
    print('fuzz: %d files x %d mutations, and out of memory at every allocation' % (len(seeds), per))


build()
png_tests()
jpeg_tests()
gif_tests()
exif_tests()
thumb_tests()
if FUZZ > 0:
    fuzz_tests()
print('%d comparisons, %d failures' % (checked, len(failures)))
sys.exit(1 if failures else 0)
