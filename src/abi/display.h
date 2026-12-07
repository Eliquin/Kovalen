/*
 * abi/display.h - the screen, for graphical programs: the definitions
 * shared by the kernel (proc/syscall_display.c) and user programs (the
 * SYS_DISPLAY_* system calls).
 *
 * HOW A PROGRAM DRAWS ON THE SCREEN
 *   1. SYS_DISPLAY_OPEN: become the screen's owner (the foreground program
 *      only, one at a time). The text console steps aside: it keeps
 *      working, but out of sight.
 *   2. Draw a whole frame in your own memory - a buffer of width x height
 *      pixels (the gfx library in user/gfx/ does the drawing).
 *   3. SYS_DISPLAY_PRESENT: the kernel copies the CHANGED rectangles of
 *      the buffer to the screen.
 *   4. Repeat 2-3. Closing the handle (or exiting, or crashing) gives the
 *      screen back, and the console reappears as it was - with whatever
 *      was printed meanwhile.
 * If a program hangs, Ctrl+Alt+Backspace takes the screen (and the
 * keyboard) back; its presents then fail with -EPIPE.
 *
 * The kernel never draws on the program's buffer and never keeps a
 * pointer to it: it only copies out of it during SYS_DISPLAY_PRESENT, so a
 * program can't confuse the kernel by changing or unmapping it.
 */
#ifndef ABI_DISPLAY_H
#define ABI_DISPLAY_H

#include <stdint.h>

/* Pixel formats. Only one so far: 32 bits, 0xXXRRGGBB (the top byte is
 * ignored by the screen - a gfx surface's alpha can stay in it). */
#define DISPLAY_FORMAT_XRGB8888  1

/*
 * refresh_mhz: how many pictures a second the screen shows, in 1/1000 Hz
 * (60000 = 60 Hz), read from the monitor's EDID: the timing it prefers
 * for exactly this resolution (the firmware is trusted to have set that
 * timing - there is no driver to ask the graphics card). 0 when unknown
 * (no EDID, or no timing for this size): assume 60 Hz. There is no
 * "vertical blank" interrupt with a firmware framebuffer, so this is the
 * rate to pace frames by, not a signal to sync to.
 */
struct display_info {
    uint32_t width, height;     /* in pixels                         */
    uint32_t format;            /* DISPLAY_FORMAT_*                  */
    uint32_t refresh_mhz;       /* 0 = unknown (was "reserved", 0)   */
};

/* A rectangle of the screen (and of the frame: they're the same size). */
struct display_rect {
    int32_t x, y;
    int32_t w, h;
};

/* The program's picture, as passed to SYS_DISPLAY_PRESENT. */
struct display_frame {
    const uint32_t *pixels;     /* pixel (x, y) is pixels[y * stride + x]   */
    uint32_t width, height;     /* must equal the display's size            */
    uint32_t stride;            /* pixels from one row to the next          */
    uint32_t reserved;          /* 0                                        */
};

/* Rectangles per SYS_DISPLAY_PRESENT, at most. */
#define DISPLAY_PRESENT_MAX_RECTS 256

/* SYS_DISPLAY_OPEN's flags. */
#define DISPLAY_OPEN_SECURE 1u  /* the kernel's secure screen only
                                 * (docs/SERVICES.md section 14): on top of
                                 * the owner, whose frames are dropped
                                 * until it ends */

#endif
