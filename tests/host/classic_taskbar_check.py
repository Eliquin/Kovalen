#!/usr/bin/env python3
"""classic_taskbar_check.py - are the battery and the flyouts on the Classic taskbar?

    classic_taskbar_check.py battery SHOT.ppm   the battery icon, left of the clock
    classic_taskbar_check.py flyout SHOT.ppm    a flyout open above the taskbar

The Classic layout's taskbar (user/programs/desktop/taskbar.c) has, left
of its clock, the tray's chevron and - with a battery - the battery icon
(battery.c's draw_battery_glyph): a light outline 19 pixels wide and 12
high. "battery" looks for that outline in the taskbar's right part: two
light rows, 11 apart, each a run of at least 13 light pixels at the same
place (the clock's text has no runs that long). Take that shot on
battery, not charging: the charger's bolt cuts the outline.

"flyout" looks for a flyout (the tray's or the battery's: ui.c's
draw_flyout, near black) standing right above the taskbar in the right
part of the screen, as bar_flyout_rect places it in the Classic layout.
Used by tests/classic-shots.sh. Exit 0 if the shot has it.
"""
import sys

from PIL import Image

TASKBAR_H = 40      # desktop.h TASKBAR_HEIGHT
RIGHT_PART = 360    # the tray, the battery, the clock and the show-desktop strip
LIGHT = 180         # every channel above this: the icon's white
RUN = 13            # the outline's straight edge is 15 long
FLYOUT = (0x24, 0x24, 0x24)     # draw_flyout's fill


def light_runs(px, y, x0, x1):
    """(start, length) of each run of light pixels in row y."""
    runs, start = [], None
    for x in range(x0, x1 + 1):
        on = x < x1 and min(px[x, y]) > LIGHT
        if on and start is None:
            start = x
        elif not on and start is not None:
            runs.append((start, x - start))
            start = None
    return runs


def has_battery(img):
    w, h = img.size
    px = img.load()
    x0 = w - RIGHT_PART
    rows = {y: [r for r in light_runs(px, y, x0, w) if r[1] >= RUN]
            for y in range(h - TASKBAR_H, h)}
    for y, runs in rows.items():
        for start, _ in runs:
            below = rows.get(y + 11, [])
            if any(abs(s - start) <= 2 for s, _ in below):
                return True
    return False


def has_flyout(img):
    w, h = img.size
    px = img.load()
    # The rows just above the taskbar (the flyout ends 4 above it).
    count = 0
    for y in range(h - TASKBAR_H - 20, h - TASKBAR_H - 6):
        for x in range(w - RIGHT_PART - 200, w):
            r, g, b = px[x, y][:3]
            if max(abs(r - FLYOUT[0]), abs(g - FLYOUT[1]), abs(b - FLYOUT[2])) <= 6:
                count += 1
    return count >= 14 * 150     # a band at least 150 wide


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("battery", "flyout"):
        sys.exit(__doc__)
    what, path = sys.argv[1], sys.argv[2]
    img = Image.open(path).convert("RGB")
    if what == "battery" and not has_battery(img):
        print(f"{path}: no battery icon on the taskbar")
        sys.exit(1)
    if what == "flyout" and not has_flyout(img):
        print(f"{path}: no flyout above the taskbar")
        sys.exit(1)


if __name__ == "__main__":
    main()
