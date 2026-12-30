#!/usr/bin/env python3
"""
make_resources.py - draw Kovalen's pictures: the icons and the wallpaper.

The graphical programs load their pictures from /res (the bootloader
loads the files in res/ into memory, see src/proc/programs.h). They are
BMP files, the format Kovalen reads (user/gfx/bmp.c). This script DRAWS
them - simple shapes, no artwork files needed - so anyone can see how
they're made and change them. The results are committed, so building
Kovalen does not need this script, Python or Pillow:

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


def shapes(path):
    """Graphics Demo: three overlapping glossy shapes."""
    img = canvas()
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([s(4), s(20), s(26), s(42)], radius=s(3), fill=(66, 133, 244, 235))
    d.ellipse([s(18), s(6), s(42), s(30)], fill=(234, 67, 53, 225))
    d.polygon([(s(30), s(22)), (s(44), s(44)), (s(16), s(44))], fill=(52, 168, 83, 225))
    gloss = Image.new("RGBA", img.size, (0, 0, 0, 0))
    ImageDraw.Draw(gloss).ellipse([s(22), s(8), s(36), s(16)], fill=(255, 255, 255, 90))
    img.alpha_composite(gloss)
    finish(img, path)


def run_box(path):
    """Run...: a small window with an arrow going in."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(6), s(8), s(42), s(40)], radius=s(3), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (250, 252, 255, 255),
                                                 (214, 224, 238, 255)), shape))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([s(6), s(8), s(42), s(40)], radius=s(3), outline=(110, 130, 160, 255),
                        width=SS)
    d.rectangle([s(7), s(9), s(41), s(14)], fill=(90, 140, 210, 255))
    d.line([s(12), s(27), s(30), s(27)], fill=(40, 120, 60, 255), width=SS * 3)
    d.polygon([(s(28), s(20)), (s(37), s(27)), (s(28), s(34))], fill=(40, 120, 60, 255))
    finish(img, path)


def info(path):
    """About: a blue disc with a white 'i'."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).ellipse([s(5), s(5), s(43), s(43)], fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (110, 170, 245, 255),
                                                 (30, 90, 190, 255)), shape))
    d = ImageDraw.Draw(img)
    d.ellipse([s(5), s(5), s(43), s(43)], outline=(20, 60, 140, 255), width=SS)
    d.ellipse([s(21), s(12), s(27), s(18)], fill=(255, 255, 255, 255))
    d.rounded_rectangle([s(21), s(21), s(27), s(36)], radius=s(1), fill=(255, 255, 255, 255))
    finish(img, path)


def battery(path):
    """The low-battery warning: a battery lying down, almost empty (red)."""
    img = canvas()
    d = ImageDraw.Draw(img)
    body = [s(4), s(13), s(40), s(35)]
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle(body, radius=s(4), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (250, 250, 252, 255),
                                                 (205, 210, 218, 255)), shape))
    d.rounded_rectangle(body, radius=s(4), outline=(60, 66, 78, 255), width=s(2))
    d.rounded_rectangle([s(40), s(19), s(45), s(29)], radius=s(1.5), fill=(60, 66, 78, 255))
    d.rounded_rectangle([s(8), s(17), s(14), s(31)], radius=s(1.5), fill=(220, 50, 40, 255))
    finish(img, path)


def user(path):
    """The Start menu's account picture: a person on a sky background."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(1), s(1), s(47), s(47)], radius=s(4), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (140, 200, 250, 255),
                                                 (60, 130, 210, 255)), shape))
    d = ImageDraw.Draw(img)
    d.ellipse([s(16), s(9), s(32), s(25)], fill=(250, 250, 252, 255))
    d.pieslice([s(8), s(26), s(40), s(58)], 180, 360, fill=(250, 250, 252, 255))
    d.rectangle([s(8), s(42), s(40), s(47)], fill=(250, 250, 252, 255))
    mask = Image.new("L", img.size, 0)
    ImageDraw.Draw(mask).rounded_rectangle([s(1), s(1), s(47), s(47)], radius=s(4), fill=255)
    out = Image.new("RGBA", img.size, (0, 0, 0, 0))
    out.paste(img, (0, 0), mask)
    write_bmp_alpha(out.resize((ICON, ICON), Image.LANCZOS), path)


def pictures(path):
    """Pictures: two photos, one tilted behind the other."""
    img = canvas()
    back = Image.new("RGBA", img.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(back)
    d.rectangle([s(10), s(8), s(40), s(32)], fill=(250, 250, 250, 255), outline=(150, 150, 160, 255),
                width=SS)
    d.rectangle([s(13), s(11), s(37), s(29)], fill=(250, 190, 120, 255))
    back = back.rotate(12, resample=Image.BICUBIC, center=(s(24), s(20)))
    img.alpha_composite(back)
    d = ImageDraw.Draw(img)
    d.rectangle([s(6), s(16), s(38), s(42)], fill=(255, 255, 255, 255), outline=(140, 145, 155, 255),
                width=SS)
    d.rectangle([s(9), s(19), s(35), s(39)], fill=(120, 190, 255, 255))
    d.ellipse([s(26), s(21), s(32), s(27)], fill=(255, 225, 90, 255))
    d.polygon([(s(9), s(39)), (s(17), s(28)), (s(24), s(35)), (s(28), s(31)), (s(35), s(39))],
              fill=(60, 160, 90, 255))
    finish(img, path)


def notepad(path):
    """Notepad: a ruled page with a pencil lying across it."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(8), s(5), s(36), s(43)], radius=s(2), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (255, 255, 255, 255),
                                                 (234, 238, 244, 255)), shape))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([s(8), s(5), s(36), s(43)], radius=s(2), outline=(150, 160, 175, 255),
                        width=SS)
    d.rectangle([s(9), s(6), s(35), s(11)], fill=(90, 150, 230, 255))      # the blue top
    for i in range(6):
        y = s(16 + i * 4.5)
        d.line([s(12), y, s(32), y], fill=(175, 195, 220, 255), width=SS)
    # The pencil: drawn level on its own canvas, then turned 40 degrees.
    pencil = Image.new("RGBA", img.size, (0, 0, 0, 0))
    p = ImageDraw.Draw(pencil)
    p.rectangle([s(14), s(21), s(36), s(27)], fill=(250, 190, 40, 255))      # the body
    p.rectangle([s(14), s(24), s(36), s(27)], fill=(225, 160, 25, 255))      # its shade
    p.rectangle([s(36), s(21), s(40), s(27)], fill=(240, 130, 150, 255))     # the eraser
    p.polygon([(s(14), s(21)), (s(14), s(27)), (s(7), s(24))], fill=(245, 215, 170, 255))
    p.polygon([(s(9.3), s(22.8)), (s(9.3), s(25.2)), (s(7), s(24))], fill=(50, 50, 60, 255))
    pencil = pencil.rotate(40, resample=Image.BICUBIC, center=(s(24), s(24)))
    img.alpha_composite(pencil, (s(3), s(6)))
    finish(img, path)


def paint(path):
    """Paint: a wooden painter's palette with colour dabs and a brush."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    sd = ImageDraw.Draw(shape)
    sd.ellipse([s(3), s(8), s(43), s(42)], fill=255)
    sd.ellipse([s(25), s(30), s(37), s(44)], fill=0)            # the notch
    sd.ellipse([s(12), s(27), s(18), s(33)], fill=0)            # the thumb hole
    img.alpha_composite(masked(vertical_gradient(img.size, (236, 200, 150, 255),
                                                 (200, 150, 95, 255)), shape))
    d = ImageDraw.Draw(img)
    dabs = [((12, 15), (230, 60, 60)), ((21, 12), (250, 190, 40)), ((30, 14), (70, 190, 90)),
            ((37, 21), (50, 130, 235)), ((24, 22), (150, 80, 200))]
    for (x, y), (r, g, b) in dabs:
        d.ellipse([s(x - 3.3), s(y - 3.3), s(x + 3.3), s(y + 3.3)], fill=(r, g, b, 255))
        d.ellipse([s(x - 1.8), s(y - 2.4), s(x - 0.2), s(y - 1)], fill=(255, 255, 255, 120))
    # The brush: drawn level on its own canvas, then turned.
    brush = Image.new("RGBA", img.size, (0, 0, 0, 0))
    b = ImageDraw.Draw(brush)
    b.rounded_rectangle([s(20), s(22.5), s(44), s(25.5)], radius=s(1.5), fill=(60, 60, 70, 255))
    b.rectangle([s(15), s(22), s(20), s(26)], fill=(200, 205, 215, 255))     # the ferrule
    b.polygon([(s(15), s(22)), (s(15), s(26)), (s(7), s(24.6)), (s(6), s(24))],
              fill=(50, 130, 235, 255))                                     # the tip
    brush = brush.rotate(-50, resample=Image.BICUBIC, center=(s(24), s(24)))
    img.alpha_composite(brush, (s(2), s(4)))
    finish(img, path)


def music(path):
    """Music: a beamed pair of notes, white on a warm rounded square."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(5), s(43), s(43)], radius=s(9), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (255, 120, 92, 255),
                                                 (214, 46, 110, 255)), shape))
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    # Two stems joined by a thick beam that rises to the right.
    d.rectangle([s(19), s(14), s(21.5), s(32)], fill=white)
    d.rectangle([s(33), s(11), s(35.5), s(29)], fill=white)
    d.polygon([(s(19), s(14)), (s(35.5), s(9.5)), (s(35.5), s(14.5)), (s(19), s(19))],
              fill=white)
    # The heads: tilted ovals, each drawn level and turned.
    for x, y in ((16.2, 32.5), (30.2, 29.5)):
        head = Image.new("RGBA", img.size, (0, 0, 0, 0))
        ImageDraw.Draw(head).ellipse([s(x - 5), s(y - 3.6), s(x + 5), s(y + 3.6)], fill=white)
        head = head.rotate(22, resample=Image.BICUBIC, center=(s(x), s(y)))
        img.alpha_composite(head)
    finish(img, path)


def recorder(path):
    """Recorder: a white microphone on its stand, on a red rounded square."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(5), s(43), s(43)], radius=s(9), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (240, 84, 84, 255),
                                                 (176, 32, 60, 255)), shape))
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    d.rounded_rectangle([s(19), s(10), s(29), s(29)], radius=s(5), fill=white)   # the head
    d.arc([s(14.5), s(16), s(33.5), s(33)], start=0, end=180, fill=white, width=s(2.2))
    d.rectangle([s(22.9), s(32.5), s(25.1), s(37)], fill=white)                    # the stem
    d.rounded_rectangle([s(17.5), s(36), s(30.5), s(38.4)], radius=s(1.2), fill=white)
    finish(img, path)


def transfers(path):
    """Transfers (TR3): two white arrows, one each way, on a teal rounded
    square - files going somewhere, and the panel item's own sign."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(5), s(43), s(43)], radius=s(9), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (40, 186, 170, 255),
                                                 (16, 112, 128, 255)), shape))
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    # The upper arrow points right, the lower one left.
    d.rounded_rectangle([s(12), s(16.2), s(32), s(19.8)], radius=s(1.8), fill=white)
    d.polygon([(s(30), s(10.5)), (s(38), s(18)), (s(30), s(25.5))], fill=white)
    d.rounded_rectangle([s(16), s(28.2), s(36), s(31.8)], radius=s(1.8), fill=white)
    d.polygon([(s(18), s(22.5)), (s(10), s(30)), (s(18), s(37.5))], fill=white)
    finish(img, path)


def camera_app(path):
    """Camera: a white camera with its lens, on a slate-blue rounded square."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(5), s(43), s(43)], radius=s(9), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (92, 120, 150, 255),
                                                 (44, 58, 80, 255)), shape))
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    d.rounded_rectangle([s(10), s(16), s(38), s(35)], radius=s(4), fill=white)      # the body
    d.rounded_rectangle([s(18), s(12), s(30), s(17)], radius=s(1.5), fill=white)    # the top
    d.ellipse([s(17), s(18.5), s(31), s(32.5)], fill=(44, 58, 80, 255))             # the lens
    d.ellipse([s(20), s(21.5), s(28), s(29.5)], fill=(120, 170, 220, 255))
    d.ellipse([s(33), s(19), s(35.5), s(21.5)], fill=(46, 184, 92, 255))           # its light
    finish(img, path)


def task_manager(path):
    """Task Manager: a dark monitor showing a busy-processor graph."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(4), s(7), s(44), s(35)], radius=s(3), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (60, 70, 92, 255),
                                                 (30, 36, 50, 255)), shape))
    d = ImageDraw.Draw(img)
    d.rectangle([s(8), s(11), s(40), s(31)], fill=(232, 242, 255, 255))     # the screen
    for x in (16, 24, 32):
        d.line([s(x), s(11), s(x), s(31)], fill=(200, 218, 240, 255), width=SS // 2)
    d.line([s(8), s(21), s(40), s(21)], fill=(200, 218, 240, 255), width=SS // 2)
    graph = [(8, 27), (12, 25), (16, 26), (20, 18), (24, 22), (28, 15), (32, 19), (36, 14),
             (40, 16)]
    d.polygon([(s(x), s(y)) for x, y in graph] + [(s(40), s(31)), (s(8), s(31))],
              fill=(150, 200, 250, 255))
    d.line([(s(x), s(y)) for x, y in graph], fill=(20, 110, 220, 255), width=SS * 2,
           joint="curve")
    d.polygon([(s(19), s(35)), (s(29), s(35)), (s(31), s(41)), (s(17), s(41))],
              fill=(90, 98, 115, 255))                                     # the stand
    d.rounded_rectangle([s(13), s(40), s(35), s(43)], radius=s(1), fill=(70, 78, 95, 255))
    finish(img, path)


def system_monitor(path):
    """System Monitor: a dark tile with a gauge (green, amber, red) and a pulse line."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(5), s(43), s(43)], radius=s(8), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (52, 64, 84, 255),
                                                 (24, 30, 42, 255)), shape))
    d = ImageDraw.Draw(img)
    box = [s(11), s(11), s(37), s(37)]
    d.arc(box, 180, 250, fill=(76, 195, 110, 255), width=s(3.5))       # in range
    d.arc(box, 254, 310, fill=(240, 180, 60, 255), width=s(3.5))       # near a limit
    d.arc(box, 314, 360, fill=(229, 75, 75, 255), width=s(3.5))        # out of range
    cx, cy = 24, 24
    angle = math.radians(235)
    d.line([(s(cx), s(cy)), (s(cx + 10 * math.cos(angle)), s(cy + 10 * math.sin(angle)))],
           fill=(240, 244, 250, 255), width=s(2))
    d.ellipse([s(cx - 2.5), s(cy - 2.5), s(cx + 2.5), s(cy + 2.5)], fill=(240, 244, 250, 255))
    pulse = [(11, 33), (18, 33), (21, 28), (24, 38), (27, 31), (29, 33), (37, 33)]
    d.line([(s(x), s(y)) for x, y in pulse], fill=(120, 190, 255, 255), width=s(1.6),
           joint="curve")
    finish(img, path)


def calculator(path):
    """Calculator: a dark body, a display and a grid of keys."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(9), s(4), s(39), s(44)], radius=s(4), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (78, 86, 104, 255),
                                                 (40, 45, 58, 255)), shape))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([s(12), s(7), s(36), s(15)], radius=s(1.5), fill=(215, 240, 225, 255))
    d.line([s(26), s(11), s(33), s(11)], fill=(40, 60, 50, 255), width=SS * 2)
    for row in range(4):
        for col in range(3):
            x, y = 12 + col * 8.5, 18 + row * 6.5
            last = col == 2 and row == 3
            fill = (60, 130, 240, 255) if last else (205, 210, 222, 255)
            d.rounded_rectangle([s(x), s(y), s(x + 6.5), s(y + 4.8)], radius=s(1), fill=fill)
    finish(img, path)


def kcalculator(path):
    """KCalculator: the Calculator's dark body with a function row (an
    accent SHIFT key and keys marked by small superscript dots) over the
    keys, and an "=" in the accent colour."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(8), s(4), s(40), s(44)], radius=s(4), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (70, 78, 98, 255),
                                                 (34, 38, 50, 255)), shape))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([s(11), s(7), s(37), s(14)], radius=s(1.5), fill=(215, 240, 225, 255))
    d.line([s(24), s(10.5), s(34), s(10.5)], fill=(40, 60, 50, 255), width=SS * 2)
    for col in range(4):                                     # the scientific row
        x = 11 + col * 6.8
        fill = (45, 125, 210, 255) if col == 0 else (120, 128, 146, 255)
        d.rounded_rectangle([s(x), s(17), s(x + 5.4), s(20.5)], radius=s(0.8), fill=fill)
    for row in range(3):
        for col in range(4):
            x, y = 11 + col * 6.8, 23 + row * 6.8
            last = col == 3 and row == 2
            fill = (45, 125, 210, 255) if last else (205, 210, 222, 255)
            d.rounded_rectangle([s(x), s(y), s(x + 5.4), s(y + 5)], radius=s(1), fill=fill)
    finish(img, path)


def terminal(path):
    """Terminal: a black console window with a prompt and a cursor."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(4), s(7), s(44), s(41)], radius=s(3.5), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (52, 56, 66, 255),
                                                 (22, 24, 30, 255)), shape))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([s(7), s(13), s(41), s(38)], radius=s(1.5), fill=(12, 12, 12, 255))
    for i in range(3):                                                   # title bar buttons
        d.ellipse([s(34 - i * 4), s(9), s(36.5 - i * 4), s(11.5)], fill=(150, 156, 170, 255))
    d.line([s(11), s(18), s(17), s(23), s(11), s(28)], fill=(22, 198, 12, 255), width=SS * 2,
           joint="curve")                                                # ">"
    d.rectangle([s(20), s(26), s(28), s(28)], fill=(204, 204, 204, 255))   # "_"
    d.line([s(11), s(33), s(30), s(33)], fill=(90, 90, 90, 255), width=SS)   # older output
    finish(img, path)


def calendar(path):
    """Calendar: a white page with a red top, two rings and the day's number."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(6), s(8), s(42), s(43)], radius=s(4), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (252, 252, 252, 255),
                                                 (222, 226, 232, 255)), shape))
    top = Image.new("L", img.size, 0)
    ImageDraw.Draw(top).rounded_rectangle([s(6), s(8), s(42), s(19)], radius=s(4), fill=255)
    ImageDraw.Draw(top).rectangle([s(6), s(14), s(42), s(19)], fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (236, 84, 84, 255),
                                                 (196, 48, 48, 255)), top))
    d = ImageDraw.Draw(img)
    for x in (15, 33):                                                   # the rings
        d.rounded_rectangle([s(x - 1.5), s(4), s(x + 1.5), s(12)], radius=s(1.5),
                            fill=(90, 96, 110, 255))
    # A grid of days, with one marked in blue.
    for row in range(3):
        for col in range(5):
            x, y = 10.5 + col * 6, 23 + row * 6
            fill = (45, 125, 210, 255) if (row, col) == (1, 3) else (160, 166, 178, 255)
            d.rounded_rectangle([s(x), s(y), s(x + 3.8), s(y + 3.8)], radius=s(0.8), fill=fill)
    finish(img, path)


def settings(path):
    """Settings: a steel gear with eight teeth and a round hole."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    d = ImageDraw.Draw(shape)
    cx = cy = s(24)
    # The teeth: eight short trapezoids around the rim, then the body.
    for k in range(8):
        a = k * math.pi / 4
        pts = []
        for da, r in ((-0.20, 15.5), (-0.13, 21.5), (0.13, 21.5), (0.20, 15.5)):
            pts.append((cx + s(r) * math.cos(a + da), cy + s(r) * math.sin(a + da)))
        d.polygon(pts, fill=255)
    d.ellipse([cx - s(16.5), cy - s(16.5), cx + s(16.5), cy + s(16.5)], fill=255)
    d.ellipse([cx - s(6.5), cy - s(6.5), cx + s(6.5), cy + s(6.5)], fill=0)   # the hole
    img.alpha_composite(masked(vertical_gradient(img.size, (196, 202, 212, 255),
                                                 (104, 112, 126, 255)), shape))
    d = ImageDraw.Draw(img)
    # A darker groove around the hole and a light ring on the face give
    # the metal some depth.
    d.ellipse([cx - s(11), cy - s(11), cx + s(11), cy + s(11)], outline=(130, 137, 150, 255),
              width=SS)
    d.ellipse([cx - s(7.5), cy - s(7.5), cx + s(7.5), cy + s(7.5)], outline=(80, 86, 98, 255),
              width=SS)
    finish(img, path)


def search(path):
    """Search: a magnifying glass - a blue lens in a light rim, and a handle."""
    img = canvas()
    d = ImageDraw.Draw(img)
    cx, cy, r = 20, 20, 13
    # The handle first, so the rim covers its end.
    a = math.radians(45)
    x0, y0 = cx + (r + 1) * math.cos(a), cy + (r + 1) * math.sin(a)
    d.line([(s(x0), s(y0)), (s(42), s(42))], fill=(70, 78, 92, 255), width=s(7))
    d.line([(s(x0 + 1), s(y0 + 1)), (s(41), s(41))], fill=(120, 130, 146, 255), width=s(3))
    lens = Image.new("L", img.size, 0)
    ImageDraw.Draw(lens).ellipse([s(cx - r), s(cy - r), s(cx + r), s(cy + r)], fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (110, 180, 245, 255),
                                                 (35, 105, 200, 255)), lens))
    d = ImageDraw.Draw(img)
    d.ellipse([s(cx - r), s(cy - r), s(cx + r), s(cy + r)], outline=(232, 238, 246, 255),
              width=s(3))
    # A glint on the glass.
    d.arc([s(cx - 8), s(cy - 8), s(cx + 8), s(cy + 8)], 200, 260, fill=(255, 255, 255, 200),
          width=s(2))
    finish(img, path)


def archive(path):
    """Kondensar: a cardboard box with a lid, closed by a zipper down the middle."""
    img = canvas()
    body = Image.new("L", img.size, 0)
    ImageDraw.Draw(body).rounded_rectangle([s(7), s(14), s(41), s(43)], radius=s(3), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (214, 162, 98, 255),
                                                 (172, 116, 60, 255)), body))
    lid = Image.new("L", img.size, 0)
    ImageDraw.Draw(lid).rounded_rectangle([s(5), s(7), s(43), s(17)], radius=s(3), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (236, 190, 128, 255),
                                                 (206, 152, 88, 255)), lid))
    d = ImageDraw.Draw(img)
    d.line([s(7), s(17), s(41), s(17)], fill=(150, 98, 48, 255), width=SS)   # under the lid
    # The zipper: a dark tape with teeth on both sides, and its pull.
    d.rectangle([s(22), s(7), s(26), s(43)], fill=(70, 74, 86, 255))
    for i in range(9):
        y = 8.5 + i * 3.8
        x = 20.5 if i % 2 == 0 else 25
        d.rectangle([s(x), s(y), s(x + 2.5), s(y + 1.8)], fill=(206, 210, 220, 255))
    d.rounded_rectangle([s(20.5), s(24), s(27.5), s(33)], radius=s(1.5),
                        fill=(45, 125, 210, 255), outline=(230, 236, 246, 255), width=SS)
    d.ellipse([s(22.8), s(29), s(25.2), s(31.4)], fill=(230, 236, 246, 255))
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
    out.convert("RGB").save(path, optimize=True)  # PNG: a fifth of the BMP


def gradient_image(w, h, stops):
    """A top-to-bottom gradient through several (position, colour) stops."""
    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        t = y / (h - 1)
        for i in range(len(stops) - 1):
            if stops[i][0] <= t <= stops[i + 1][0]:
                (t0, c0), (t1, c1) = stops[i], stops[i + 1]
                k = (t - t0) / (t1 - t0)
                c = tuple(int(c0[j] + (c1[j] - c0[j]) * k) for j in range(3))
                break
        for x in range(w):
            px[x, y] = c
    return img.convert("RGBA")


def wallpaper_dusk(path, w=800, h=450):
    """Dusk: an evening sky over layers of hills, each a little paler."""
    out = gradient_image(w, h, [(0.0, (22, 26, 58)), (0.45, (92, 58, 112)),
                                (0.72, (232, 128, 98)), (1.0, (250, 196, 128))])
    glow = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    ImageDraw.Draw(glow).ellipse([w * 0.62 - 110, h * 0.64 - 110, w * 0.62 + 110,
                                  h * 0.64 + 110], fill=(255, 190, 130, 110))
    out.alpha_composite(glow.filter(ImageFilter.GaussianBlur(50)))
    sun = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    ImageDraw.Draw(sun).ellipse([w * 0.62 - 30, h * 0.64 - 30, w * 0.62 + 30, h * 0.64 + 30],
                                fill=(255, 226, 170, 255))
    out.alpha_composite(sun.filter(ImageFilter.GaussianBlur(1.5)))
    hills = [(0.66, 34, 1.3, 0.4, (120, 70, 110)), (0.74, 28, 2.1, 1.7, (84, 50, 92)),
             (0.83, 22, 1.7, 3.1, (52, 34, 70)), (0.92, 16, 2.6, 0.9, (30, 22, 46))]
    for base, amp, freq, phase, colour in hills:
        layer = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        pts = [(x, h * base - amp * math.sin(x / w * math.pi * freq + phase)
                - amp * 0.4 * math.sin(x / w * math.pi * freq * 3.1 + phase * 2))
               for x in range(0, w + 8, 8)]
        ImageDraw.Draw(layer).polygon(pts + [(w, h), (0, h)], fill=colour + (255,))
        out.alpha_composite(layer.filter(ImageFilter.GaussianBlur(1)))
    out.convert("RGB").save(path, optimize=True)


def wallpaper_aurora(path, w=800, h=450):
    """Aurora: green and teal curtains of light across a night sky."""
    out = gradient_image(w, h, [(0.0, (6, 12, 26)), (0.6, (10, 30, 48)), (1.0, (8, 20, 30))])
    for colour, base, amp, phase, width in [((60, 230, 160, 170), 0.42, 50, 0.0, 46),
                                            ((40, 190, 220, 130), 0.52, 40, 1.9, 34),
                                            ((150, 110, 240, 90), 0.34, 36, 3.4, 26)]:
        band = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        pts = [(x, h * base + amp * math.sin(x / w * math.pi * 2.2 + phase))
               for x in range(-16, w + 24, 8)]
        ImageDraw.Draw(band).line(pts, fill=colour, width=width, joint="curve")
        out.alpha_composite(band.filter(ImageFilter.GaussianBlur(22)))
    stars = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(stars)
    seed = 12345
    for _ in range(140):                    # a fixed pseudo-random sky
        seed = (seed * 1103515245 + 12345) % (1 << 31)
        x = seed % w
        seed = (seed * 1103515245 + 12345) % (1 << 31)
        y = seed % int(h * 0.75)
        d.point((x, y), fill=(255, 255, 255, 60 + seed % 120))
    out.alpha_composite(stars)
    ground = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    pts = [(x, h * 0.9 - 14 * math.sin(x / w * math.pi * 3 + 1) - 6 * math.sin(x / 23.0))
           for x in range(0, w + 8, 8)]
    ImageDraw.Draw(ground).polygon(pts + [(w, h), (0, h)], fill=(4, 8, 14, 255))
    out.alpha_composite(ground)
    out.convert("RGB").save(path, optimize=True)


def virtual_keyboard(path):
    """Virtual Keyboard: a white keyboard of three key rows and a space bar,
    on a teal rounded square (the app that types by clicking)."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(5), s(43), s(43)], radius=s(9), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (64, 176, 196, 255),
                                                 (28, 104, 136, 255)), shape))
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    d.rounded_rectangle([s(9), s(14), s(39), s(35)], radius=s(3), fill=white)       # the board
    key = (28, 104, 136, 255)
    for row, (y, keys, x0) in enumerate(((16.5, 6, 11.5), (21.5, 6, 12.8), (26.5, 6, 11.5))):
        for i in range(keys):
            x = x0 + i * 4.3
            d.rounded_rectangle([s(x), s(y), s(x + 3.2), s(y + 3.4)], radius=s(0.8), fill=key)
    d.rounded_rectangle([s(16), s(30.8), s(32), s(33.2)], radius=s(0.8), fill=key)  # space
    finish(img, path)


def magnifier(path):
    """Magnifier: a white magnifying glass - a ring with a handle - on an
    indigo rounded square, a lighter disc inside the ring."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(5), s(43), s(43)], radius=s(9), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (104, 112, 232, 255),
                                                 (60, 64, 168, 255)), shape))
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    d.line([s(27.5), s(27.5), s(37), s(37)], fill=white, width=s(5))              # the handle
    d.ellipse([s(10), s(10), s(31), s(31)], fill=white)                           # the ring
    d.ellipse([s(13.5), s(13.5), s(27.5), s(27.5)], fill=(168, 196, 255, 255))    # the glass
    d.ellipse([s(16), s(16), s(20), s(20)], fill=(226, 236, 255, 255))            # its shine
    finish(img, path)


def snip_icon(path):
    """Snip: a white dashed selection corner and a pair of scissors on a
    teal rounded square."""
    img = canvas()
    shape = Image.new("L", img.size, 0)
    ImageDraw.Draw(shape).rounded_rectangle([s(5), s(5), s(43), s(43)], radius=s(9), fill=255)
    img.alpha_composite(masked(vertical_gradient(img.size, (52, 196, 186, 255),
                                                 (18, 120, 140, 255)), shape))
    d = ImageDraw.Draw(img)
    white = (255, 255, 255, 255)
    for k in range(0, 5):                                                       # dashed frame
        x = 11 + k * 6
        d.line([s(x), s(11), s(x + 3), s(11)], fill=white, width=s(2))
        d.line([s(11), s(x), s(11), s(x + 3)], fill=white, width=s(2))
    d.line([s(22), s(22), s(37), s(37)], fill=white, width=s(3))               # the blades
    d.line([s(22), s(37), s(37), s(22)], fill=white, width=s(3))
    d.ellipse([s(17), s(32), s(25), s(40)], outline=white, width=s(2.5))       # the rings
    d.ellipse([s(17), s(17), s(25), s(25)], outline=white, width=s(2.5))
    finish(img, path)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = sys.argv[1].rstrip("/")
    folder(f"{out}/folder.bmp")
    document(f"{out}/file.bmp")
    document(f"{out}/image.bmp", picture_lines)
    application(f"{out}/app.bmp")
    disk(f"{out}/disk.bmp")
    shapes(f"{out}/shapes.bmp")
    run_box(f"{out}/run.bmp")
    info(f"{out}/info.bmp")
    battery(f"{out}/battery.bmp")
    user(f"{out}/user.bmp")
    pictures(f"{out}/pictures.bmp")
    notepad(f"{out}/notepad.bmp")
    paint(f"{out}/paint.bmp")
    task_manager(f"{out}/taskmgr.bmp")
    system_monitor(f"{out}/sysmon.bmp")
    music(f"{out}/music.bmp")
    recorder(f"{out}/recorder.bmp")
    camera_app(f"{out}/cameraapp.bmp")
    transfers(f"{out}/transfers.bmp")
    virtual_keyboard(f"{out}/vkeyboard.bmp")
    magnifier(f"{out}/magnifier.bmp")
    snip_icon(f"{out}/snip.bmp")
    calculator(f"{out}/calc.bmp")
    kcalculator(f"{out}/kcalc.bmp")
    terminal(f"{out}/terminal.bmp")
    settings(f"{out}/settings.bmp")
    calendar(f"{out}/calendar.bmp")
    search(f"{out}/search.bmp")
    archive(f"{out}/archive.bmp")
    wallpaper(f"{out}/wallpaper.png")
    wallpaper_dusk(f"{out}/dusk.png")
    wallpaper_aurora(f"{out}/aurora.png")
    print("wrote", out)


if __name__ == "__main__":
    main()
