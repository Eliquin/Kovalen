#!/usr/bin/env python3
"""version_corner_check.py - is the build's version drawn in the corner?

    version_corner_check.py SHOT.ppm login|lock|first [SHOT.ppm ...]

The login screen shows which Kovalen this is in its bottom right corner
(user/programs/login/version.c): three lines of light text, above the
Restart / Shut down buttons. The lock screen must NOT (K1443, audit 16
R2-10: a locked screen doesn't tell anyone at the keyboard the exact
build; the version stays on the login screen and in Settings > About). This counts the light pixels where those
lines go; too few means they are missing. "first" is the login
screen's first stage (owner, 25 December 2026): only the Log in button
and the corner row, so the version must NOT be there (the row sits
below the area). Used by tests/secure-screen-test.sh. Exit 0 if every
shot is as it should be.
"""
import sys

from PIL import Image

# Where the three lines are (version.c and the callers in login/main.c
# and login/secure.c), as distances from the bottom right corner:
# (left, top, right, bottom). Login: 16 from the right, ending 12 above
# the buttons (34 high, 16 from the bottom); lock: 18 and 14.
AREAS = {
    "login": (340, 128, 16, 62),
    "lock": (340, 80, 18, 12),      # where it was before K1443: to be empty
    "first": (340, 128, 16, 62),    # the login screen's area, to be empty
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
        if where in ("first", "lock"):
            if n >= MIN_LIGHT:
                what = "the first stage" if where == "first" else "the lock screen (K1443)"
                bad.append(f"{path}: {what} shows the version ({n} light pixels)")
        elif n < MIN_LIGHT:
            bad.append(f"{path}: the version is not in the corner ({n} light pixels)")
    if bad:
        print("; ".join(bad))
        sys.exit(1)


if __name__ == "__main__":
    main()
