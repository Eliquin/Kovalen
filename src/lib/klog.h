/*
 * klog.h - the kernel's status messages: "[  OK  ] Timer running at 1000 Hz".
 *
 * Every message the kernel prints about ITSELF - a boot step done, a
 * device found, a problem - goes through klog instead of a bare kprintf:
 *
 *   klog_ok("Timer: %d Hz", TIMER_HZ);           [  OK  ] Timer: 1000 Hz
 *   klog_detail("Channel 0 of the PIT");                    · Channel 0 of the PIT
 *   klog_info("PS/2 mouse: none");               [ INFO ] PS/2 mouse: none
 *   klog_warn("ACPI: bad checksum");             [ WARN ] ACPI: bad checksum
 *   klog_fail("No usable disk controller");      [FAILED] No usable disk controller
 *
 * What klog adds over kprintf:
 *   - one look for every message: a coloured status tag, details indented
 *     under the step they belong to, long text word-wrapped to the screen
 *     (with the indent kept), and always starting on a fresh line
 *   - a HISTORY: every message is kept (with the time it happened), so the
 *     `log` command can show the boot messages again later, after they
 *     scrolled away - or just the problems: `log problems`
 *   - COUNTS of each kind, for the summary at the end of the boot
 *   - the serial port gets plain text without colour codes
 *
 * The message is ONE line of text without '\n' (klog adds it). klog is safe
 * to call anywhere, including interrupt handlers.
 */
#ifndef LIB_KLOG_H
#define LIB_KLOG_H

#include <stdint.h>
#include <stdbool.h>
#include "lib/format.h"

enum klog_level {
    KLOG_OK,        /* a step worked                                   */
    KLOG_INFO,      /* worth knowing, nothing wrong                    */
    KLOG_WARN,      /* something is missing or odd; we carry on        */
    KLOG_FAIL,      /* something that should work does not             */
    KLOG_DETAIL,    /* more about the message just before              */
};

void klog(enum klog_level level, const char *format, ...) KPRINTF_FORMAT(2, 3);

#define klog_ok(...)     klog(KLOG_OK, __VA_ARGS__)
#define klog_info(...)   klog(KLOG_INFO, __VA_ARGS__)
#define klog_warn(...)   klog(KLOG_WARN, __VA_ARGS__)
#define klog_fail(...)   klog(KLOG_FAIL, __VA_ARGS__)
#define klog_detail(...) klog(KLOG_DETAIL, __VA_ARGS__)

/* How many messages of each kind so far (details are not counted). */
struct klog_counts {
    uint64_t ok, info, warn, fail;
};
void klog_get_counts(struct klog_counts *out);

/*
 * The boot is over. The boot's messages stay in the history for good;
 * later messages take turns in the space that is left (the oldest go).
 */
void klog_boot_finished(void);

/* Print the history (the `log` command); problems_only: just the
 * warnings and failures, each with the details that followed it. */
void klog_print_history(bool problems_only);

/* The whole history as plain text, one "[time] message" per line, into
 * out[size] ('\0'-terminated, cut short if it doesn't fit). Returns the
 * length. For saving the log to a file (`log save`, `wifi log save`). */
size_t klog_history_text(char *out, size_t size);

/*
 * THE STREAM: every message as the serial port has it, one line each,
 * in a ring of the newest KLOG_STREAM_SIZE bytes - for the log kept on
 * the disk across reboots (fs/logkeep.c). A reader keeps its own
 * position (start at 0: everything still there): klog_stream_read copies
 * up to `size` bytes from it on and moves it; bytes it was too late for
 * are added to *lost (may be NULL) and skipped. Any context.
 */
#define KLOG_STREAM_SIZE (128u * 1024u)
size_t   klog_stream_read(uint64_t *position, char *out, size_t size, uint64_t *lost);
uint64_t klog_stream_position(void);

/* The last `count` messages, with their times, printed with no locks
 * taken: for crash reports (lib/crash_report.c). */
void klog_print_recent(unsigned count);

/*
 * Format one message as it appears on screen, word-wrapped to `width`
 * characters (0 = no wrapping). Returns the length; `out` is always
 * '\0'-terminated. With `colors` false: plain text. Used by klog itself
 * and by its tests.
 */
size_t klog_render(enum klog_level level, const char *text, unsigned width,
                   bool colors, char *out, size_t size);

#endif
