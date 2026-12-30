/*
 * magnifier_zoom.h - the Magnifier's zoom steps, shared by the two that
 * change the zoom: the Magnifier app (user/programs/magnifier, its Zoom
 * slider) and the desktop (magnify.c: Super+Plus / Super+Minus and
 * Super+wheel while the lens is shown, K792). One list, so a step the
 * desktop takes is always one the app's slider sits on.
 *
 * Every 1x .. 32x a person needs (percent), closer at the low end where
 * each step shows a big change. Pure: no state, no system calls.
 */
#ifndef MAGNIFIER_ZOOM_H
#define MAGNIFIER_ZOOM_H

#include <stdint.h>

#define MAG_ZOOM_STEPS 16
#define MAG_ZOOM_STEP_LIST \
    { 100, 125, 150, 200, 250, 300, 400, 500, 600, 800, 1000, 1200, 1600, 2000, 2400, 3200 }

/* The step after zoom_pct going up (dir > 0) or down (dir < 0): the
 * nearest step strictly above or below it, or the end of the list it is
 * already at (or past). dir 0: the nearest step. */
static inline uint32_t mag_zoom_next(uint32_t zoom_pct, int dir)
{
    static const uint32_t steps[MAG_ZOOM_STEPS] = MAG_ZOOM_STEP_LIST;
    if (dir > 0) {
        for (int i = 0; i < MAG_ZOOM_STEPS; i++)
            if (steps[i] > zoom_pct)
                return steps[i];
        return steps[MAG_ZOOM_STEPS - 1];
    }
    if (dir < 0) {
        for (int i = MAG_ZOOM_STEPS - 1; i >= 0; i--)
            if (steps[i] < zoom_pct)
                return steps[i];
        return steps[0];
    }
    uint32_t best = steps[0], gap = UINT32_MAX;
    for (int i = 0; i < MAG_ZOOM_STEPS; i++) {
        uint32_t d = steps[i] > zoom_pct ? steps[i] - zoom_pct : zoom_pct - steps[i];
        if (d < gap) {
            gap = d;
            best = steps[i];
        }
    }
    return best;
}

#endif
