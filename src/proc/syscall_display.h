/*
 * syscall_display.h - the screen system calls (SYS_DISPLAY_*), implemented
 * in syscall_display.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_DISPLAY_H
#define PROC_SYSCALL_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define DISPLAY_SYSCALL(name) \
    int64_t name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)

/* Set up (after the scheduler and the input devices): starts the thread
 * behind Ctrl+Alt+Backspace. Without a screen, the calls give -ENODEV. */
void display_init(void);

/* True if graphical programs can have the screen (display_init worked). */
bool display_available(void);
/* Does process `pid` own the screen now (the desktop; not the secure
 * screen on top of it)? K835: only it says which app is in front. */
bool display_owned_by(int64_t pid);
/* The process whose secure screen is on top of the owner now (the
 * kernel's /bin/login --secure), or 0: tests (K1400) and the log. */
int64_t display_cover_pid(void);
/* How many frames, and pixels, the secure screen has sent to the screen
 * since boot (K1441: it sends only what changed; tests count them). */
void display_cover_presents(uint64_t *frames, uint64_t *pixels);

/* Take the screen back for the console from whatever program has it (as
 * Ctrl+Alt+Backspace does; `why` names who, for the log). True if one had
 * it. May block: not from interrupts. */
bool display_take_back(const char *why);

/* Tests only (audit 7, K962): `hook` runs while a present brings pixels
 * in with display_lock dropped; display_test_lock_is_free says whether
 * the lock can be taken at that moment. */
void display_test_present_fault_hook(void (*hook)(void));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool display_test_present_fault_hook_disarm(void);
bool display_test_lock_is_free(void);

/* A locked session (session/secure.c): the owner's frames are dropped and
 * the console stays away even while no secure screen runs. Off: the
 * owner is seen again (or the console, if there is none). */
void display_hold(bool on);

/*
 * The refresh rate the monitor's EDID gives for a width x height mode, in
 * millihertz (60000 = 60 Hz), or 0 if it says nothing usable: a bad
 * header or checksum, no detailed timing of exactly that size (an
 * interlaced one doesn't count), or a rate outside 20-500 Hz. The first
 * matching timing wins: the EDID lists the preferred one first. Pure;
 * KTESTed with made-up EDIDs.
 */
uint32_t display_edid_refresh_mhz(const uint8_t edid[128], uint32_t width, uint32_t height);

/*
 * The present copy's order (pure, KTESTed): call copy_row(context, y, x,
 * w) for every row piece of the `count` rectangles (already cut to the
 * screen, w and h > 0), in ONE pass from the top row to the bottom one -
 * on each row, the pieces left to right. Stops at the first non-zero
 * return and returns it; 0 when all were copied. `check(context)` runs
 * every 64 rows (a revoked handle, a killed caller): non-zero stops too.
 */
struct display_rect;
int display_sweep(const struct display_rect *rects, size_t count,
                  int (*copy_row)(void *context, int32_t y, int32_t x, int32_t w),
                  int (*check)(void *context), void *context);

DISPLAY_SYSCALL(sys_display_open);
DISPLAY_SYSCALL(sys_display_info);
DISPLAY_SYSCALL(sys_display_present);

#endif
