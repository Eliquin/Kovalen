#!/usr/bin/env python3
"""make_login_wallpaper.py - the login screen's picture, res/login.png
(committed, like the other pictures in res/; run again if Glass Waves
changes).

    make_login_wallpaper.py res/wallpaper.png res/login.png
    make_login_wallpaper.py --avatar res/wallpaper.png res/login-k.png

Glass Waves (res/wallpaper.png, 1920x1080) has the Kovalen logo - the K
in its blue square and the word - a quarter of the way down, where the
login screen's card sits. The login screen gets the same picture with
the logo higher, above the card:

  1. The sky behind the logo is rebuilt: it is a smooth gradient, so
     each column is joined straight from just above the logo to just
     below it, then softened.
  2. Where the logo is, it is told from that sky by how far each pixel
     is from it (a soft mask, so its smooth edges stay smooth).
  3. The logo is put back LIFT pixels higher, on the rebuilt sky.

--avatar: the login screen's round picture before a name is typed
(owner, December 2026): the logo's K in a circle of the logo's own blue,
the K in the middle (make_avatar), drawn at 4 times the size and scaled
down to AVATAR pixels for a smooth edge; outside the circle it is
transparent.

Needs Pillow.
"""
import sys

from PIL import Image, ImageFilter

# The logo's box in Glass Waves (found from the picture: the icon starts
# at x 668, the word ends at x 1247; y 263 to 384), with a margin.
BOX = (640, 236, 1280, 412)
LIFT = 150      # 1080-pixel rows: from 24-36% of the height to 10-22%


def rebuild_sky(img):
    """The picture with the logo's box filled from above and below."""
    sky = img.copy()
    px = sky.load()
    x0, y0, x1, y1 = BOX
    for x in range(x0, x1):
        top = img.getpixel((x, y0 - 1))
        bottom = img.getpixel((x, y1))
        for y in range(y0, y1):
            t = (y - y0 + 1) / (y1 - y0 + 1)
            px[x, y] = tuple(round(top[i] + (bottom[i] - top[i]) * t) for i in range(3))
    # Soften the filled box only, so it carries the sky's own smoothness.
    patch = sky.crop((x0 - 20, y0 - 20, x1 + 20, y1 + 20)).filter(ImageFilter.GaussianBlur(12))
    inner = patch.crop((20, 20, 20 + x1 - x0, 20 + y1 - y0))
    sky.paste(inner, (x0, y0))
    return sky


def logo_mask(img, sky):
    """How much of each pixel in the box is logo: 0 sky, 255 logo."""
    x0, y0, x1, y1 = BOX
    mask = Image.new("L", img.size, 0)
    m = mask.load()
    a, b = img.load(), sky.load()
    for y in range(y0, y1):
        for x in range(x0, x1):
            d = max(abs(a[x, y][i] - b[x, y][i]) for i in range(3))
            m[x, y] = max(0, min(255, (d - 6) * 255 // 30))
    return mask


# The K icon in Glass Waves: a 120-pixel blue square at (670, 263). In it
# the white "K" spans x 26-70, y 21-97 (the dot right of it, to x 93); the
# square's blue runs from TOP at its top to BOTTOM at its bottom.
ICON = (670, 263, 790, 383)
K_BOX = (26, 21, 70, 97)
MARK_RIGHT = 93         # the dot's right edge
TOP, BOTTOM = (118, 174, 252), (35, 99, 180)
AVATAR = 96             # the login screen's circle (main.c, AVATAR_R 48)
K_HEIGHT = 0.52         # the K's height in the circle, of its diameter


def make_avatar(src, out):
    """The circle: the square's own blue gradient, and its white "K."
    lifted off it (how much brighter than the blue each pixel is), scaled
    so the K is K_HEIGHT of the circle and centred on the K itself."""
    from PIL import ImageDraw
    img = Image.open(src).convert("RGB")
    icon = img.crop(ICON)
    big = AVATAR * 4
    scale = K_HEIGHT * big / (K_BOX[3] - K_BOX[1])
    # The mark: white over the blue, as coverage 0-255.
    w, h = icon.size
    mark = Image.new("L", (w, h), 0)
    ip, mp = icon.load(), mark.load()
    for y in range(h):
        t = y / (h - 1)
        bg = [TOP[i] + (BOTTOM[i] - TOP[i]) * t for i in range(3)]
        for x in range(w):
            c = ip[x, y]
            # how far from the blue toward white, by the channel that moves most
            a = max((c[i] - bg[i]) / max(255 - bg[i], 1) for i in range(3))
            # Only the K and its dot (with a margin for their soft edges):
            # the square's own edge and sheen are not part of the mark,
            # and neither is a faint glow (under 20%).
            inside = K_BOX[0] - 4 <= x <= MARK_RIGHT + 4 and K_BOX[1] - 4 <= y <= K_BOX[3] + 4
            mp[x, y] = round(a * 255) if inside and a >= 0.2 else 0
            mp[x, y] = max(0, min(255, mp[x, y]))
    mark = mark.resize((round(w * scale), round(h * scale)), Image.LANCZOS)
    # The circle, its gradient top to bottom.
    disc = Image.new("RGBA", (big, big))
    dp = disc.load()
    for y in range(big):
        t = y / (big - 1)
        col = tuple(round(TOP[i] + (BOTTOM[i] - TOP[i]) * t) for i in range(3)) + (255,)
        for x in range(big):
            dp[x, y] = col
    kx = (K_BOX[0] + K_BOX[2]) / 2 * scale
    ky = (K_BOX[1] + K_BOX[3]) / 2 * scale
    white = Image.new("RGBA", mark.size, (255, 255, 255, 255))
    disc.paste(white, (round(big / 2 - kx), round(big / 2 - ky)), mark)
    circle = Image.new("L", (big, big), 0)
    ImageDraw.Draw(circle).ellipse((0, 0, big - 1, big - 1), fill=255)
    disc.putalpha(circle)
    disc.resize((AVATAR, AVATAR), Image.LANCZOS).save(out, optimize=True)


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--avatar":
        make_avatar(sys.argv[2], sys.argv[3])
        return
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    img = Image.open(sys.argv[1]).convert("RGB")
    sky = rebuild_sky(img)
    mask = logo_mask(img, sky)
    x0, y0, x1, y1 = BOX
    logo = img.crop(BOX)
    out = sky.copy()
    out.paste(logo, (x0, y0 - LIFT), mask.crop(BOX))
    out.save(sys.argv[2], optimize=True)


if __name__ == "__main__":
    main()
