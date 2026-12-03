#!/usr/bin/env python3
"""
make_resources.py - draw LearnOS's pictures: the icons and the wallpaper.

The graphical programs load their pictures from /res (the bootloader
loads the files in res/ into memory, see src/proc/programs.h). They are
BMP files, the format LearnOS reads (user/gfx/bmp.c). This script DRAWS
them - simple shapes, no artwork files needed - so anyone can see how
they're made and change them. The results are committed, so building
LearnOS does not need this script, Python or Pillow:

    python3 tools/make_resources.py res/

Icons are 48x48 with transparency (32-bit BMPs with an alpha channel, the
"V4" header). They are drawn 4 times larger and then shrunk, which gives
them smooth (anti-aliased) edges. The wallpaper is 24-bit (no
transparency needed), 960x540: the programs stretch it to the screen with
smooth scaling, and soft shapes like these stay soft when stretched.
"""
import math
import struct
import sys

from PIL import Image, ImageDraw, ImageFilter

ICON = 48           # final icon size
SS = 4              # supersampling factor
BIG = ICON * SS


def write_bmp_alpha(image, path):
    """A 32-bit BMP with a V4 header and an alpha mask (bottom-up rows)."""
    image = image.convert("RGBA")
    w, h = image.size
    stride = w * 4
    offset = 14 + 108
    total = offset + stride * h
    out = bytearray()
    out += b"BM" + struct.pack("<IHHI", total, 0, 0, offset)
    out += struct.pack("<IiiHHIIiiII", 108, w, h, 1, 32, 3, stride * h, 2835, 2835, 0, 0)
    out += struct.pack("<IIII", 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)
    out += struct.pack("<I", 0x73524742)            # "sRGB"
    out += b"\0" * 48                                # endpoints and gamma: unused
    pixels = image.load()
    for y in reversed(range(h)):
        for x in range(w):
            r, g, b, a = pixels[x, y]
            out += bytes((b, g, r, a))
    with open(path, "wb") as f:
        f.write(out)


def canvas():
    return Image.new("RGBA", (BIG, BIG), (0, 0, 0, 0))


def s(v):
    """Icon coordinates are given for 48x48; scale them to the big canvas."""
    return int(round(v * SS))


def finish(image, path):
    # A soft drop shadow under the shape, then shrink with a good filter.
    alpha = image.getchannel("A")
    shadow = Image.new("RGBA", image.size, (0, 0, 0, 0))
    shadow.putalpha(alpha.point(lambda a: a * 70 // 255))
    shadow = shadow.filter(ImageFilter.GaussianBlur(SS * 1.2))
    base = Image.new("RGBA", image.size, (0, 0, 0, 0))
    base.alpha_composite(shadow, (0, s(1)))
    base.alpha_composite(image)
    write_bmp_alpha(base.resize((ICON, ICON), Image.LANCZOS), path)


def vertical_gradient(size, top, bottom):
    w, h = size
    g = Image.new("RGBA", size)
    px = g.load()
    for y in range(h):
        t = y / max(h - 1, 1)
        c = tuple(int(top[i] + (bottom[i] - top[i]) * t) for i in range(4))
        for x in range(w):
            px[x, y] = c
    return g


def masked(fill, mask):
    out = Image.new("RGBA", fill.size, (0, 0, 0, 0))
    out.paste(fill, (0, 0), mask)
    return out


def folder(path):
    img = canvas()
    # The back with its tab.
    back = Image.new("L", img.size, 0)
    d = ImageDraw.Draw(back)
    d.rounded_rectangle([s(4), s(9), s(22), s(18)], radius=s(3), fill=255)
    d.rounded_rectangle([s(4), s(12), s(44), s(40)], radius=s(3), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (230, 160, 40, 255),
                                                 (200, 120, 20, 255)), back))
    # The front flap.
    front = Image.new("L", img.size, 0)
    ImageDraw.Draw(front).rounded_rectangle([s(4), s(17), s(44), s(40)], radius=s(3), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (255, 214, 102, 255),
                                                 (246, 178, 50, 255)), front))
    ImageDraw.Draw(img).line([s(6), s(18), s(42), s(18)], fill=(255, 236, 170, 255), width=SS)
    finish(img, path)


def document(path, accent=None):
    img = canvas()
    shape = Image.new("L", img.size, 0)
    d = ImageDraw.Draw(shape)
    d.polygon([(s(10), s(4)), (s(30), s(4)), (s(39), s(13)), (s(39), s(44)), (s(10), s(44))],
              fill=255)
    paper = masked(vertical_gradient(img.size, (255, 255, 255, 255), (232, 236, 242, 255)), shape)
    img.alpha_composite(paper)
    d = ImageDraw.Draw(img)
    d.polygon([(s(10), s(4)), (s(30), s(4)), (s(39), s(13)), (s(39), s(44)), (s(10), s(44))],
              outline=(150, 160, 175, 255), width=SS)
    d.polygon([(s(30), s(4)), (s(30), s(13)), (s(39), s(13))], fill=(205, 212, 224, 255),
              outline=(150, 160, 175, 255))
    if accent is None:
        for i, w in enumerate([20, 22, 16, 22, 18]):
            y = s(18 + i * 5)
            d.line([s(14), y, s(14 + w), y], fill=(160, 170, 186, 255), width=int(SS * 1.5))
    else:
        accent(d)
    finish(img, path)


def picture_lines(d):
    """The 'image file' icon: a little landscape on the page."""
    d.rectangle([s(14), s(18), s(35), s(38)], fill=(120, 190, 255, 255))
    d.ellipse([s(27), s(20), s(33), s(26)], fill=(255, 220, 90, 255))
    d.polygon([(s(14), s(38)), (s(21), s(28)), (s(27), s(34)), (s(30), s(31)), (s(35), s(38))],
              fill=(60, 160, 90, 255))


def application(path):
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(8), s(43), s(40)], radius=s(4), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (70, 80, 100, 255),
                                                 (40, 46, 60, 255)), shape))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([s(5), s(8), s(43), s(15)], radius=s(4), fill=(96, 140, 255, 255))
    d.rectangle([s(5), s(12), s(43), s(15)], fill=(96, 140, 255, 255))
    for i, c in enumerate([(255, 95, 86), (255, 189, 46), (39, 201, 63)]):
        d.ellipse([s(8 + i * 4), s(10), s(10.5 + i * 4), s(12.5)], fill=c + (255,))
    # A prompt: ">_"
    d.line([s(11), s(21), s(16), s(25), s(11), s(29)], fill=(140, 255, 160, 255), width=SS * 2,
           joint="curve")
    d.line([s(19), s(30), s(27), s(30)], fill=(220, 230, 240, 255), width=SS * 2)
    finish(img, path)


def disk(path):
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(4), s(14), s(44), s(36)], radius=s(5), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (210, 215, 225, 255),
                                                 (150, 158, 172, 255)), shape))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([s(4), s(14), s(44), s(36)], radius=s(5), outline=(110, 118, 132, 255),
                        width=SS)
    d.line([s(6), s(28), s(42), s(28)], fill=(120, 128, 142, 255), width=SS)
    d.ellipse([s(35), s(30), s(39), s(34)], fill=(60, 220, 110, 255))
    for i in range(4):
        d.line([s(9 + i * 3), s(31), s(9 + i * 3), s(33)], fill=(100, 108, 122, 255), width=SS)
    finish(img, path)


def wallpaper(path, w=960, h=540):
    """Soft glowing shapes on a deep blue-violet gradient."""
    img = Image.new("RGB", (w, h))
    px = img.load()
    top, bottom = (18, 32, 72), (70, 30, 96)
    for y in range(h):
        t = y / (h - 1)
        for x in range(w):
            u = x / (w - 1)
            k = t * 0.8 + u * 0.2
            px[x, y] = tuple(int(top[i] + (bottom[i] - top[i]) * k) for i in range(3))
    glow = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(glow)
    for cx, cy, r, c in [(0.78, 0.30, 220, (90, 140, 255, 90)),
                         (0.20, 0.80, 260, (200, 90, 220, 70)),
                         (0.55, 0.65, 160, (60, 200, 230, 60))]:
        d.ellipse([cx * w - r, cy * h - r, cx * w + r, cy * h + r], fill=c)
    glow = glow.filter(ImageFilter.GaussianBlur(70))
    # Gentle waves of light.
    waves = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(waves)
    for k in range(5):
        pts = [(x, h * (0.58 + 0.05 * k) + 30 * math.sin(x / w * math.pi * 2 + k * 0.7))
               for x in range(0, w + 8, 8)]
        d.line(pts, fill=(255, 255, 255, 26 - k * 4), width=3)
    waves = waves.filter(ImageFilter.GaussianBlur(1.2))
    out = img.convert("RGBA")
    out.alpha_composite(glow)
    out.alpha_composite(waves)
    out.convert("RGB").save(path)       # Pillow writes a plain 24-bit BMP


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = sys.argv[1].rstrip("/")
    folder(f"{out}/folder.bmp")
    document(f"{out}/file.bmp")
    document(f"{out}/image.bmp", picture_lines)
    application(f"{out}/app.bmp")
    disk(f"{out}/disk.bmp")
    wallpaper(f"{out}/wallpaper.bmp")
    print("wrote", out)


if __name__ == "__main__":
    main()
