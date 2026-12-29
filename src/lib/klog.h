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

/*
 * The same with the SOURCE given (K444): the record's source is exactly
 * `source` (cut to KLOG_SOURCE_MAX - 1 bytes) and its text exactly the
 * formatted message, whatever either holds; the screen, the serial port
 * and `log` show "source: message", as klog would. For a source that
 * the "Name: " rule below can't see - a name with other characters
 * (a program's file name may hold anything), one longer than a source
 * may be, or a message that itself starts like "Name: ". klog keeps the
 * rule, so the kernel's many fixed "Timer: ..." lines need no change.
 */
void klog_from(enum klog_level level, const char *source, const char *format, ...)
    KPRINTF_FORMAT(3, 4);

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

/*
 * THE LOG AS RECORDS (G8c; docs/AI.md 3.1: honest machine-readable
 * state). The same history `log` shows, as fields instead of text, for a
 * program - an agent among them - that must not parse screen lines:
 * SYS_HWINFO's HWINFO_LOG_ENTRIES (abi/hwinfo.h) hands these out.
 *
 *   sequence  1, 2, 3 ... over the whole boot, one per message - also
 *             for a message the history had no room for, so a gap in
 *             the numbers is a gap in what was kept, never a silent one
 *   time_ms   uptime when it was logged
 *   level     enum klog_level
 *   source    who said it: the one klog_from was given (K444: a
 *             program's line, "files[12] uid 1000", is logged so); for
 *             klog, the start of the message up to ": " when that is a
 *             short name ("Timer", "Wi-Fi", "PS/2 mouse"); a detail with
 *             none of its own has its message's. "" when there is none
 *   text      the rest of the message
 *
 * klog_entries copies up to `max` of them with sequence >= `from` (0:
 * from the oldest kept), oldest first, and fills *info. Any context but
 * an interrupt handler.
 */
#define KLOG_SOURCE_MAX 32              /* with its '\0'                   */
#define KLOG_TEXT_MAX   160             /* with its '\0': longer is cut    */
#define KLOG_ENTRY_CUT  (1u << 0)       /* the text was cut to fit         */
#define KLOG_ENTRY_BOOT (1u << 1)       /* logged during the boot          */
struct klog_entry {
    uint64_t sequence;
    uint64_t time_ms;
    uint8_t  level;
    uint8_t  flags;                     /* KLOG_ENTRY_*                    */
    char     source[KLOG_SOURCE_MAX];
    char     text[KLOG_TEXT_MAX];
};
struct klog_entries_info {
    uint64_t first_kept;                /* the oldest sequence still kept  */
    uint64_t next;                      /* the sequence the next one gets  */
    uint64_t boot_lost;                 /* boot messages that didn't fit   */
};
size_t klog_entries(uint64_t from, struct klog_entry *out, size_t max,
                    struct klog_entries_info *info);
/* The kernel tests only (KASSERTed): called before klog_entries looks at
 * its i-th entry, to log in the middle of a read. NULL: none. */
void klog_test_between_entries(void (*hook)(size_t i));

/* The source of a message (see above): its length in `text`, 0 if none.
 * Shared with the tests. */
size_t klog_source_length(const char *text);

/*
 * For the lib benchmark (lib_bench.c, K887): a log book of its own - a
 * history and a stream like the kernel's, in pages of its own - and one
 * line recorded into it the way klog records one (formatted, kept in the
 * history, rendered for the serial port, put in the stream), with no
 * console. Measuring then never overwrites the kernel's own log, and
 * measures klog, not the screen. NULL: no memory.
 */
struct klog_book;
struct klog_book *klog_bench_book_new(void);
void klog_bench_book_free(struct klog_book *book);
void klog_bench_line(struct klog_book *book, enum klog_level level, const char *format, ...)
    KPRINTF_FORMAT(3, 4);

/* The last `count` messages, with their times, printed with no locks
 * taken: for crash reports (lib/crash_report.c). */
void klog_print_recent(unsigned count);
/* One history slot's text rendered (unwrapped, no colours) from a bounded
 * copy: at most `text_size` bytes of `text` (and at most the history's
 * slot size, less its '\0') are read, '\0' or not - a slot whose writer
 * was stopped mid-copy has none (K887). Same result as klog_render. */
size_t klog_render_bounded(enum klog_level level, const char *text, size_t text_size,
                           char *out, size_t size);

/*
 * Format one message as it appears on screen, word-wrapped to `width`
 * characters (0 = no wrapping). Returns the length; `out` is always
 * '\0'-terminated. With `colors` false: plain text. Used by klog itself
 * and by its tests.
 */
size_t klog_render(enum klog_level level, const char *text, unsigned width,
                   bool colors, char *out, size_t size);

#endif
