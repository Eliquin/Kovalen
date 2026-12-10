#!/usr/bin/env python3
"""make_login_wallpaper.py - the login screen's picture, res/login.png
(committed, like the other pictures in res/; run again if Glass Waves
changes).

    make_login_wallpaper.py res/wallpaper.png res/login.png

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


def main():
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
