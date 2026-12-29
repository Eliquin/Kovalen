/*
 * abi/log.h - SYS_LOG: any program's lines in the kernel log (K144).
 * Shared by the kernel (proc/program_log.c) and programs (kovalen.h's
 * program_log()).
 *
 * Before it, only process 1 could write there (INIT_LOG), and a graphical
 * program's console output went to a screen nobody sees under the
 * desktop. Now every program can say what went wrong, and its problems
 * are counted with the kernel's own: `log problems`, the System
 * Monitor's warnings and failures.
 *
 * SYS_LOG (a1 = op)
 *   LOG_WRITE (unsigned level, const char *text, size_t length) -> bytes kept
 *       One line into the kernel log at LOG_INFO, LOG_WARNING or
 *       LOG_PROBLEM ([ INFO ], [ WARN ], [FAILED]). The KERNEL puts who
 *       wrote it in front - the program's name, its pid and its account
 *       (and the agent it runs as, "agent N", K889), never anything the
 *       caller says:
 *
 *           [FAILED] files[12] uid 1000: can't list /disk/photos: I/O error
 *
 *       The text is one line of at most LOG_LINE_MAX bytes: longer text is
 *       cut there (the answer says how much was kept), a '\0' ends it
 *       early, and control characters - a newline, an escape sequence,
 *       DEL, the C1 controls - and malformed UTF-8 become '?', so a
 *       program can't start a second line, forge another program's tag
 *       or move the console's cursor.
 *       Errors: -EINVAL (a bad level, length 0), -EFAULT (bad pointer),
 *       -EAGAIN (over the rate limit: the line is dropped).
 *
 *       THE RATE LIMIT is a token bucket per process: LOG_BURST lines at
 *       once, then one more every LOG_REFILL_MS. A line over the limit is
 *       dropped and counted; the next line that gets through is preceded
 *       by one warning, "files[12] uid 1000: 37 lines dropped (too many
 *       at once)", and so is the program's end if lines were dropped
 *       since. A program that logs in a loop costs the log a few lines a
 *       second, never more.
 *
 *   LOG_READ (uint64_t *cursor, struct log_record *out, size_t max) -> records
 *       Root only (-EPERM). The newest program lines (the last
 *       LOG_RECORDS_KEPT, dropped-line notes included) with who wrote
 *       them, oldest first, from sequence number *cursor on (0: all that
 *       are still kept); *cursor is moved past the last one given. initk
 *       reads these to give each service the lines its processes wrote
 *       (INIT_MSG_LOG, abi/init.h): `group` is the writer's service group
 *       (abi/process.h).
 *
 *   LOG_PREVIOUS_PATH (char *out, size_t size) -> 0
 *       Root only (-EPERM; an agent: -EACCES). Where the boot before's
 *       kernel log is kept on the system disk (fs/logkeep.h), for `log
 *       previous` and `crashes previous` (G8d stage 4). -ENOENT: no
 *       system disk, so no such log; -ERANGE: `size` is too small
 *       (LOG_PATH_MAX is always enough).
 */
#ifndef ABI_LOG_H
#define ABI_LOG_H

#include <stdint.h>

/* SYS_LOG operations. */
#define LOG_WRITE           1u
#define LOG_READ            2u
#define LOG_PREVIOUS_PATH   3u

/* Levels. */
#define LOG_INFO            0u      /* worth knowing, nothing wrong        */
#define LOG_WARNING         1u      /* odd or missing; the program goes on */
#define LOG_PROBLEM         2u      /* something that should work does not */

#define LOG_LINE_MAX        200u    /* bytes of text in one line           */
#define LOG_BURST           20u     /* lines at once...                     */
#define LOG_REFILL_MS       250u    /* ...then one per this long (4 a second) */
#define LOG_RECORDS_KEPT    64u     /* for LOG_READ                        */
#define LOG_PATH_MAX        256u    /* LOG_PREVIOUS_PATH's longest answer   */

struct log_record {
    uint64_t sequence;              /* 1, 2, 3, ... over the whole boot    */
    uint64_t time_ms;               /* uptime when it was written          */
    int64_t  pid;
    int64_t  group;                 /* its service group                   */
    uint32_t uid;
    uint8_t  level;                 /* LOG_*                               */
    uint8_t  reserved[3];
    char     name[32];              /* the program's name, cut to fit      */
    char     text[LOG_LINE_MAX + 8];/* as logged, without the tag; '\0'-ended */
};
_Static_assert(sizeof(struct log_record) == 280, "struct log_record is ABI");

#endif
