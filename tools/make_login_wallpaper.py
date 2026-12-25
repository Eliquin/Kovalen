#!/usr/bin/env python3
"""make_login_wallpaper.py - the login screen's round picture before a
name is typed, res/login-k.png (committed, like the other pictures in
res/; run again if Glass Waves changes).

    make_login_wallpaper.py --avatar res/wallpaper.png res/login-k.png

(It also made res/login.png, Glass Waves with the logo moved up for the
old login card (K352); since the login screen shows the desktop picture
itself (owner, 25 December 2026, K774) that picture and that mode are
gone.)

--avatar (owner, December 2026): the logo's K in a circle of the logo's
own blue, the K in the middle (make_avatar), drawn at 4 times the size
and scaled down to AVATAR pixels for a smooth edge; outside the circle
it is transparent.

Needs Pillow.
"""
import sys

from PIL import Image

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
    if len(sys.argv) != 4 or sys.argv[1] != "--avatar":
        sys.exit(__doc__)
    make_avatar(sys.argv[2], sys.argv[3])


if __name__ == "__main__":
    main()
