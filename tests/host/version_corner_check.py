#!/usr/bin/env python3
"""version_corner_check.py - is the build's version drawn in the corner?

    version_corner_check.py SHOT.ppm login|lock [SHOT.ppm login|lock ...]

The login and lock screens show which Kovalen this is in their bottom
right corner (user/programs/login/version.c): three lines of light text,
above the Restart / Shut down buttons on the login screen, in the corner
itself on the lock screen. This counts the light pixels where those
lines go; too few means they are missing. Used by
tests/secure-screen-test.sh. Exit 0 if every shot has them.
"""
import sys

from PIL import Image

# Where the three lines are (version.c and the callers in login/main.c
# and login/secure.c), as distances from the bottom right corner:
# (left, top, right, bottom). Login: 16 from the right, ending 12 above
# the buttons (34 high, 16 from the bottom); lock: 18 and 14.
AREAS = {
    "login": (340, 128, 16, 62),
    "lock": (340, 80, 18, 12),
}
MIN_LIGHT = 150     # the three lines have about 450; an empty corner none


def light_pixels(path, where):
    img = Image.open(path).convert("RGB")
    w, h = img.size
    left, top, right, bottom = AREAS[where]
    px = img.load()
    return sum(1 for y in range(h - top, h - bottom) for x in range(w - left, w - right)
               if min(px[x, y]) > 200)


def main():
    args = sys.argv[1:]
    if not args or len(args) % 2:
        sys.exit(__doc__)
    bad = []
    for path, where in zip(args[::2], args[1::2]):
        n = light_pixels(path, where)
        if n < MIN_LIGHT:
            bad.append(f"{path}: the version is not in the corner ({n} light pixels)")
    if bad:
        print("; ".join(bad))
        sys.exit(1)


if __name__ == "__main__":
    main()
