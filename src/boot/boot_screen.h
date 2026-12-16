/*
 * boot_screen.h - the picture you see while Kovalen starts.
 *
 *   +--------------------------------------------------------------+
 *   |  L E A R N O S   (big striped logo)   |  Helium-166           |
 *   |                                       |  x86_64 kernel        |
 *   |                                       |  Build 2026-12-03 ... |
 *   |  ==========================================================  |
 *   |  [  OK  ] Bootloader handoff: Limine 9.3.4                    |
 *   |           · UEFI (64-bit) firmware                            |
 *   |  [  OK  ] CPU: Intel(R) Core(TM) i7-7700K CPU @ 4.20GHz      |
 *   |  ...           (the boot messages scroll here)                |
 *   |                                                               |
 *   |  Setting up the disks...                                72%   |
 *   |  [##########################################              ]   |
 *   |  ==========================================================  |
 *   |  Kovalen (c) 2026     A new journey begins...           >>>   |
 *   +--------------------------------------------------------------+
 *
 * The messages themselves are ordinary klog messages (lib/klog.h): the
 * boot screen only narrows the console to the middle part (a "text
 * window", see drivers/screen.c) and draws the pictures around it. So
 * every boot message - also the ones drivers print on their own - lands
 * in the right place, and without a screen everything still goes to the
 * serial port as plain text.
 *
 * If the screen is too small for the pictures, the boot screen is simply
 * not used: messages appear on the plain console as before.
 */
#ifndef BOOT_BOOT_SCREEN_H
#define BOOT_BOOT_SCREEN_H

#include <stdbool.h>
#include <stddef.h>         /* size_t (boot_pause_parse) */

/* Draw the boot screen (right after the screen works). */
void boot_screen_start(void);

/* Update the progress bar: `percent` done (0-100, never goes back), now
 * working on `task` ("Setting up memory"). */
void boot_screen_progress(unsigned percent, const char *task);

/*
 * The boot is over: fill the bar and, if `pause` is set, leave the screen
 * up for a moment so the messages can be read - a short moment if all
 * went well; longer (up to 15 seconds) if there were warnings or failures.
 * Any key ends the pause early. Then the screen is cleared for the shell.
 * Needs the timer and the keyboard, so only call it at the very end.
 */
void boot_screen_finish(bool pause);

/*
 * When the finished boot screen waits (Boot hardening item 6):
 *   ALWAYS    a moment when all went well; up to 15 s for any problem
 *   PROBLEMS  only when something was logged as a warning or a failure
 *             (the default)
 *   FAILURES  only for failures, not for warnings
 *   NEVER     not at all (the boot option `nopause` is the same)
 * Chosen by the boot option bootpause=always|problems|failures|never,
 * else by root's setting `config set boot pause.when <value>` (the file
 * /home/root/Settings/boot.conf), else PROBLEMS. Call after the homes
 * are mounted, before boot_screen_finish.
 */
enum boot_pause { BOOT_PAUSE_ALWAYS, BOOT_PAUSE_PROBLEMS, BOOT_PAUSE_FAILURES, BOOT_PAUSE_NEVER };
void boot_screen_choose_pause(void);
enum boot_pause boot_screen_pause(void);

/* The value of `when` in section [pause] of a settings file's text (with
 * or without quotes); `fallback` if absent or not one of the four. */
enum boot_pause boot_pause_parse(const char *text, size_t size, enum boot_pause fallback);

#endif
