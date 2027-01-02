/*
 * log.c - what went wrong, written down: Files' own log, and what is
 * left behind when Files itself crashes.
 *
 * WHY A FILE
 * A graphical program's console output goes to a screen nobody sees
 * under the desktop. Every problem goes into the kernel log (SYS_LOG,
 * K144: a warning tagged "files[12] uid 1000:", in `log problems` and the
 * System Monitor's counts) - but that log is root's to read, it keeps
 * only a few hundred lines and they are cut at 200 bytes. So Files also
 * keeps its own log, a plain text file anyone can read with Notepad or
 * `cat`:
 *
 *   /config/files.log      (on the disk when there is one: kept across
 *                           restarts; in memory otherwise)
 *   /tmp/files.log         when /config can't be written
 *
 * One line per problem, with the time and the process:
 *
 *   2026-12-07 14:05:03 files[12]: can't list /disk/photos: I/O error
 *
 * Each line also goes to the console (the serial port on a test machine
 * or a VM), so a problem is visible in a serial log as well. The file is
 * kept small: past FILES_LOG_BYTES it becomes files.log.old (one
 * generation) and a new one starts. A burst of the same kind of problem
 * (a copy of 10 000 unreadable files) is limited by the callers, and
 * here at most FILES_BURST lines per FILES_BURST_MS are written; the lines
 * dropped are counted in the next one that is written.
 *
 * WHEN FILES CRASHES
 * The kernel already reports a crash of any program: the summary goes
 * to the kernel log (`log problems`) with the function and its callers,
 * and the desktop says "Files has stopped working". What it can't know
 * is what Files was doing. So the fault signals (SIGSEGV, SIGBUS, SIGFPE,
 * SIGILL) get a handler which writes one more line here - the signal,
 * the address, the folder shown and the last activity ("copying /a to
 * /b"), also into the kernel log as a problem - and leaves a note,
 * files.recover, with the folder, so the next Files opens where the last
 * one was and says it crashed. A Files that was opened there from such a
 * note and crashes there again marks the note "again": the next start
 * opens its usual folder, so one bad folder can't crash Files at every
 * start (audit 18 F8). Then it puts
 * the default action back and returns: the instruction faults again and
 * the kernel's crash report follows as before. The handler uses only
 * system calls and snprintf (no malloc, no locks; program_log is both):
 * safe in a handler.
 */
#include "files.h"
#include "lib/time.h"

#define FILES_LOG_BYTES  (64 * 1024)
#define FILES_LINE_MAX   512
#define FILES_BURST      40
#define FILES_BURST_MS   5000

static char log_path[FILE_PATH_MAX];       /* "": the default places        */
static bool log_quiet;                      /* no console copy (self-test)   */
static uint64_t burst_start;
static unsigned burst_count, dropped;
static char activity[FILE_PATH_MAX + 64];   /* what we are doing right now   */
static char shown_folder[FILE_PATH_MAX];    /* for the crash note            */
static char recover_path[FILE_PATH_MAX];    /* "": FILES_RECOVER (not in the */
                                            /* self-test's own log)          */
static char reopened[FILE_PATH_MAX];        /* opened from a crash note      */
static unsigned problems_logged;

void files_log_use(const char *path, bool quiet)
{
    strlcpy(log_path, path != NULL ? path : "", sizeof log_path);
    log_quiet = quiet;
    burst_start = 0;
    burst_count = dropped = 0;
}

const char *files_log_where(void)
{
    return log_path[0] != '\0' ? log_path : FILES_LOG;
}

unsigned files_log_count(void)
{
    return problems_logged;
}

/* "2026-12-07 14:05:03" (or the uptime, when the clock isn't set). */
static void stamp(char *out, size_t size)
{
    int64_t now = 0;
    if (unix_time(&now) == 0 && now > 0) {
        struct date_time dt;
        time_from_unix(now, &dt);
        snprintf(out, size, "%d-%02u-%02u %02u:%02u:%02u", (int)dt.year, dt.month, dt.day,
                 dt.hour, dt.minute, dt.second);
    } else {
        snprintf(out, size, "+%lu ms", (unsigned long)uptime_ms());
    }
}

/* Append `text` to the file at `path`, starting a new file (the old one
 * kept as .old) when it is too big. Only system calls: also used from
 * the crash handler. */
static int append_to(const char *path, const char *text, size_t length)
{
    struct file_info info;
    if (file_stat(path, &info) == 0 && info.size + length > FILES_LOG_BYTES) {
        char old[FILE_PATH_MAX];
        if (snprintf(old, sizeof old, "%s.old", path) < sizeof old) {
            file_delete(old);
            if (file_rename(path, old) < 0)
                file_delete(path);      /* can't keep it: start afresh */
        }
    }
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_APPEND);
    if (h < 0)
        return h;
    long n = file_write(h, text, length);
    int err = handle_close(h);
    if (n < 0)
        return (int)n;
    return (size_t)n == length ? err : -ENOSPC;
}

/* Write a finished line to the log file (the first place that works). */
static void write_line(const char *line, size_t length)
{
    if (log_path[0] != '\0') {
        append_to(log_path, line, length);
        return;
    }
    if (append_to(FILES_LOG, line, length) < 0)
        append_to(FILES_LOG_FALLBACK, line, length);
}

/* files_log runs on the window's thread and on a copy's worker (jobs.c:
 * its failures are logged as they happen): the burst counts and the
 * file's lines are one thread's at a time. */
static mutex_t log_lock;

void files_log(const char *format, ...)
{
    char line[FILES_LINE_MAX], when[32], what[FILES_LINE_MAX];
    va_list args;
    va_start(args, format);
    vsnprintf(what, sizeof what, format, args);
    va_end(args);
    mutex_lock(&log_lock);
    problems_logged++;
    uint64_t now = uptime_ms();
    if (burst_start == 0 || now - burst_start > FILES_BURST_MS) {
        burst_start = now;
        burst_count = 0;
    }
    if (++burst_count > FILES_BURST) {
        dropped++;
        mutex_unlock(&log_lock);
        return;
    }
    /* The kernel log too (K144), where `log problems` and the System
     * Monitor count it; the kernel puts "files[pid] uid N:" in front and
     * cleans the text itself. Not from the self-test. */
    if (!log_quiet)
        program_log(LOG_WARNING, "%s%s", what, dropped > 0 ? " (and problems before it "
                                                             "were not logged)" : "");
    stamp(when, sizeof when);
    size_t n = snprintf(line, sizeof line, "%s files[%ld]: ", when, (long)getpid());
    if (dropped > 0 && n < sizeof line) {
        n += snprintf(line + n, sizeof line - n, "(%u more problems were not logged) ",
                      dropped);
        dropped = 0;
    }
    if (n < sizeof line)
        n += snprintf(line + n, sizeof line - n, "%s", what);
    if (n > sizeof line - 2)
        n = sizeof line - 2;
    /* One line: control characters (a name with a newline) become '?'. */
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)line[i] < 0x20)
            line[i] = '?';
    line[n++] = '\n';
    line[n] = '\0';
    write_line(line, n);
    if (!log_quiet)
        console_write(line, n);
    mutex_unlock(&log_lock);
}

void files_log_report(const char *what, const struct op_report *r)
{
    if (r->failures == 0 && !r->cancelled)
        return;
    files_log("%s: %u problem%s%s (%u files, %u folders, %lu bytes done)", what, r->failures,
              r->failures == 1 ? "" : "s", r->cancelled ? ", cancelled" : "", r->files,
              r->folders, (unsigned long)r->bytes);
    /* The failures were logged one by one as they happened (report_hook);
     * the notes ("x was kept: it wasn't completely copied") were not. */
    for (int i = 0; i < REPORT_LINES; i++)
        if (r->lines[i][0] != '\0' &&
            (report_hook == NULL || strncmp(r->lines[i], "Couldn't ", 9) != 0 ||
             strstr(r->lines[i], " into itself") != NULL))
            files_log("  %s", r->lines[i]);
}

/* ------------------------------------------------------ what we do -- */

void files_activity(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(activity, sizeof activity, format, args);
    va_end(args);
}

void files_showing(const char *folder)
{
    strlcpy(shown_folder, folder != NULL ? folder : "", sizeof shown_folder);
}

/* ------------------------------------------------------------ crashes -- */

static const char *signal_text(int signal)
{
    switch (signal) {
    case SIGSEGV: return "a bad memory access (SIGSEGV)";
    case SIGBUS:  return "a misaligned access (SIGBUS)";
    case SIGFPE:  return "an arithmetic error (SIGFPE)";
    case SIGILL:  return "an illegal instruction (SIGILL)";
    default:      return "a fault";
    }
}

static void on_fault(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)context;
    char line[FILES_LINE_MAX], when[32];
    stamp(when, sizeof when);
    size_t n = snprintf(line, sizeof line,
                        "%s files[%ld]: CRASHED with %s at address %p, showing \"%s\", "
                        "last doing: %s. The kernel log has the crash report (log problems).\n",
                        when, (long)getpid(), signal_text(signal),
                        info != NULL ? (void *)info->fault_address : NULL,
                        shown_folder, activity[0] != '\0' ? activity : "nothing in particular");
    if (n >= sizeof line)
        n = sizeof line - 1;
    write_line(line, n);
    console_write(line, n);
    /* And the kernel log, beside the kernel's crash report: one system
     * call, no locks (K144). */
    program_log(LOG_PROBLEM, "crashed with %s at %p, showing \"%s\", last doing: %s",
                signal_text(signal), info != NULL ? (void *)info->fault_address : NULL,
                shown_folder, activity[0] != '\0' ? activity : "nothing in particular");
    /* Where to start again - unless this Files was started there after a
     * crash and crashed there again (audit 18 F8): then the note says
     * "again", and the next start opens its usual folder instead of
     * crashing in the same place for ever. */
    const char *note = recover_path[0] != '\0' ? recover_path
                     : log_path[0] == '\0' ? FILES_RECOVER : NULL;
    if (shown_folder[0] != '\0' && note != NULL) {
        int h = file_open(note, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        if (h >= 0) {
            file_write(h, shown_folder, strlen(shown_folder));
            if (reopened[0] != '\0' && strcmp(reopened, shown_folder) == 0)
                file_write(h, "\nagain\n", 7);
            handle_close(h);
        }
    }
    /* SIGNAL_RESETHAND put the default action back: returning runs the
     * instruction again, it faults again, and the kernel ends the
     * program with its crash report. */
}

void files_crash_guard(void)
{
    static const int signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL };
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; i++)
        if (signal_handle(signals[i], on_fault, SIGNAL_RESETHAND) < 0)
            files_log("can't watch for crashes (signal %d): the kernel's crash report "
                      "will be all there is", signals[i]);
}

void files_recover_use(const char *path)
{
    strlcpy(recover_path, path != NULL ? path : "", sizeof recover_path);
}

void files_crash_reopened(const char *folder)
{
    strlcpy(reopened, folder != NULL ? folder : "", sizeof reopened);
}

bool files_crash_note(char *folder, size_t size, bool *again)
{
    const char *note = recover_path[0] != '\0' ? recover_path : FILES_RECOVER;
    *again = false;
    int h = file_open(note, FILE_READ | FILE_NOFOLLOW);
    if (h < 0)
        return false;
    long n = file_read(h, folder, size - 1);
    handle_close(h);
    file_delete(note);
    if (n < 0)
        n = 0;
    folder[n] = '\0';
    char *end = strchr(folder, '\n');
    if (end != NULL) {
        *end = '\0';
        *again = strncmp(end + 1, "again", 5) == 0;
    }
    return true;
}
