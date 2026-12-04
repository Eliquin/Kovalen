/*
 * session.c - start the desktop after the boot, or the console.
 * The rules, and the console/graphics boundary, are in session.h.
 */
#include <stdint.h>
#include "session/session.h"
#include "shell/shell.h"
#include "shell/jobs.h"
#include "proc/process.h"
#include "proc/programs.h"
#include "proc/syscall_display.h"
#include "abi/syscall.h"
#include "abi/exceptions.h"
#include "boot/boot_info.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/errno.h"

#define DESKTOP_PROGRAM "desktop"
/* After a crash, a short pause before the restart: the crashed desktop's
 * programs notice it is gone and close in the meantime. */
#define RESTART_DELAY_MS 500

const char *session_desktop_program(void)
{
    return DESKTOP_PROGRAM;
}

const char *session_desktop_unavailable(void)
{
    if (screen_width() == 0) {
        /* Say exactly why: "no usable screen (the graphics mode is ...)". */
        static char reason[sizeof boot_info()->framebuffer_problem + 32];
        ksnprintf(reason, sizeof reason, "no usable screen (%s)",
                  boot_info()->framebuffer_problem[0] ? boot_info()->framebuffer_problem
                                                      : "unknown reason");
        return reason;
    }
    if (!display_available())
        return "graphics are not available (see 'log problems')";
    const void *image;
    size_t size;
    if (!program_find(DESKTOP_PROGRAM, &image, &size))
        return "the desktop program is not on the boot disk";
    return NULL;
}

const char *session_end_name(enum session_end end)
{
    switch (end) {
    case SESSION_LEFT:       return "closed by the user";
    case SESSION_FAILED:     return "stopped with an error";
    case SESSION_GAVE_UP:    return "crashed too often";
    case SESSION_CANT_START: return "could not be started";
    }
    return "ended";
}

/*
 * Remember when the desktop crashed; true if that makes too many crashes
 * in the window. `times` holds up to SESSION_MAX_CRASHES entries.
 */
static bool too_many_crashes(uint64_t *times, int *count, uint64_t now)
{
    int kept = 0;
    for (int i = 0; i < *count; i++)
        if (now - times[i] < SESSION_CRASH_WINDOW_MS)
            times[kept++] = times[i];
    *count = kept;
    times[(*count)++] = now;
    return *count >= SESSION_MAX_CRASHES;
}

enum session_end session_run(const char *const *argv, size_t argc, const char *cwd)
{
    uint64_t crash_times[SESSION_MAX_CRASHES];
    int crash_count = 0;
    for (unsigned attempt = 1;; attempt++) {
        struct process *p;
        /* SPAWN_FOREGROUND: it owns the screen and input from its first
         * instruction - nothing can slip in between (session.h). */
        /* The desktop is the user's (proc/cred.h), whoever asks for it -
         * even a shell that `su`-ed to root. */
        struct cred user = CRED_USER;
        int err = process_spawn_as(argv[0], argv, argc, NULL, cwd, SPAWN_FOREGROUND, &user,
                                   &p);
        if (err < 0) {
            klog_fail("Session: can't start %s: %s", argv[0], error_name(err));
            return SESSION_CANT_START;
        }
        klog_info("Session: %s started (process %ld%s)", argv[0], process_pid(p),
                  attempt > 1 ? ", restarted" : "");

        /* jobs_wait_foreground gives our reference back, so keep one of
         * our own to ask afterwards HOW it was ended. */
        struct process *watched = process_find(process_pid(p));
        int code = jobs_wait_foreground(p);
        int64_t ended_by = watched != NULL ? process_ended_by(watched) : 0;
        if (watched != NULL)
            process_put(watched);

        /*
         * Ended from a task manager (SYS_PROCESS_END): the person wanted
         * THIS desktop gone - typically because it stopped responding -
         * not to leave the graphical session. So it is started again,
         * like after a crash, and counted like one: something that ends
         * the desktop over and over is not left to loop forever.
         * (Ctrl+C, the other way to get EXIT_KILLED, still means "leave".)
         */
        if (code == EXIT_KILLED && ended_by != 0) {
            klog_info("Session: %s was ended by process %ld; starting it again",
                      argv[0], ended_by);
            if (too_many_crashes(crash_times, &crash_count, timer_uptime_ms())) {
                klog_fail("Session: %s ended %d times within %d seconds; not restarting it",
                          argv[0], crash_count, SESSION_CRASH_WINDOW_MS / 1000);
                return SESSION_GAVE_UP;
            }
            thread_sleep_ms(RESTART_DELAY_MS);
            continue;
        }
        if (code == 0 || code == EXIT_KILLED) {
            klog_info("Session: %s closed (%s)", argv[0],
                      code == 0 ? "by the user" : "stopped with Ctrl+C");
            return SESSION_LEFT;
        }
        if (!EXIT_IS_CRASH(code)) {
            klog_warn("Session: %s stopped with exit code %d", argv[0], code);
            return SESSION_FAILED;
        }

        klog_warn("Session: %s crashed: %s", argv[0],
                  exception_name_of(EXIT_CRASH_VECTOR(code)));
        if (too_many_crashes(crash_times, &crash_count, timer_uptime_ms())) {
            klog_fail("Session: %s crashed %d times within %d seconds; "
                      "not restarting it", argv[0], crash_count, SESSION_CRASH_WINDOW_MS / 1000);
            return SESSION_GAVE_UP;
        }
        kprintf("%s crashed; starting it again...\n", argv[0]);
        thread_sleep_ms(RESTART_DELAY_MS);
    }
}

enum session_end session_run_desktop(const char *cwd)
{
    const char *argv[] = { DESKTOP_PROGRAM };
    return session_run(argv, 1, cwd);
}

/* Why the console was chosen, or NULL to start the desktop. */
static const char *console_reason(void)
{
    if (boot_cmdline_has("console"))
        return "the boot menu asked for the console";
    return session_desktop_unavailable();
}

void session_start(void)
{
    /* From here on this thread is the person at the computer: the
     * desktop and the console shell act as `user` (shell/users.c has su
     * and sudo). Everything before - the boot - ran as root. */
    cred_set_current(CRED_USER);
    const char *reason = console_reason();
    if (reason == NULL) {
        klog_info("Session: starting the desktop");
        enum session_end end = session_run_desktop("/");
        if (end != SESSION_LEFT) {
            /* The user didn't ask for the console: say why they got it. */
            kprintf("\nThe desktop %s. You are at the console; 'desktop' tries again,\n"
                    "'log problems' shows what went wrong.\n", session_end_name(end));
        }
        klog_info("Session: console (after the desktop %s)", session_end_name(end));
    } else {
        klog_info("Session: console, because %s", reason);
    }
    shell_run();
}
