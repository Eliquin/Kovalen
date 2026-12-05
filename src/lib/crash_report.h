/*
 * crash_report.h - the parts every kernel crash report shares.
 *
 * panic() and the CPU exception handler (arch/x86_64/idt.c) each print
 * their own headline - the message, or the exception and its registers -
 * and then this CONTEXT, which is what you need to make sense of it later:
 *
 *   --- context ---
 *   Kovalen 0.1-dev (stage 8), built 2026-12-03 16:23 UTC; up 12.345 s
 *   Thread 'desktop' running 'desktop' (process 1)
 *   Physical RAM:  ...          (mm/mem_stats.h)
 *   Kernel heap:   ...
 *   Last kernel messages:
 *     [  11.902] [ INFO ] Session: desktop started (process 1)
 *     ...
 *   Watchdog: 2 event(s) (...); the last:   (drivers/sensors/watchdog.h)
 *     [  40.120] hung thread: 'nvme0' ...
 *
 * Everything here works with the machine in a bad state: no locks, no
 * memory allocation, every pointer checked. Output goes to the screen
 * (panic_begin() has taken it back from the desktop, if it had it) AND
 * the serial port, so a report survives even a broken screen.
 *
 * The report ends with a fixed marker line, "=== END OF CRASH REPORT ===",
 * so tools reading the serial log can cut it out.
 */
#ifndef LIB_CRASH_REPORT_H
#define LIB_CRASH_REPORT_H

#include <stddef.h>
#include <stdint.h>

/* The marker that starts every kernel crash report on the serial log. */
#define CRASH_REPORT_MARKER "*** KERNEL CRASH ***"
#define CRASH_REPORT_END    "=== END OF CRASH REPORT ==="

/* Print the shared context block (see above). */
void crash_report_context(void);

/*
 * What kind of memory `address` is, in words: "a NULL pointer (+0x14)",
 * "user memory", "a kernel stack's GUARD PAGE", "the kernel's code
 * (vfs_open+0x45)", "not a valid (canonical) address", ...
 * Always zero-terminates out[size].
 */
void crash_describe_address(uint64_t address, char *out, size_t size);

#endif
