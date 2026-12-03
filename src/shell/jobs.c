/*
 * jobs.c - shell commands that start and manage user programs.
 *
 *   run hello                 start a program and wait for it
 *   run spin &                start it in the background (a "job")
 *   jobs                      list the background jobs
 *   kill 3                    stop process 3
 *   programs                  list the programs on the boot disk
 *
 * While a program runs in the foreground, the shell waits; Ctrl+C stops
 * the program. Background jobs run alongside the shell; when one finishes,
 * the shell reports it before the next prompt.
 *
 * The shell is part of the kernel, so it is the "parent" of the programs
 * it starts in the kernel's sense: it holds a reference to each until it
 * has collected the exit code (process_wait + process_release).
 */
#include <stdint.h>
#include "shell/jobs.h"
#include "shell/common.h"
#include "proc/process.h"
#include "proc/programs.h"
#include "abi/exceptions.h"
#include "input/tty.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

#define MAX_JOBS 16

static struct process *jobs[MAX_JOBS];

/* "exit code 0", "killed", "crashed: Page fault" */
static void describe_exit(int code, char *text, size_t size)
{
    if (code == EXIT_KILLED)
        ksnprintf(text, size, "killed");
    else if (EXIT_IS_CRASH(code))
        ksnprintf(text, size, "crashed: %s", exception_name_of(EXIT_CRASH_VECTOR(code)));
    else
        ksnprintf(text, size, "exit code %d", code);
}

static void report_exit(struct process *p, int code)
{
    char text[64];
    describe_exit(code, text, sizeof text);
    kprintf("[%ld] %s: %s\n", process_pid(p), p->name, text);
}

void jobs_reap(void)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        int code;
        if (jobs[i] == NULL || process_wait(jobs[i], &code, false, timer_ticks()) != 0)
            continue;
        report_exit(jobs[i], code);
        process_release(jobs[i]);
        jobs[i] = NULL;
    }
}

/* Wait for a foreground program; Ctrl+C kills it. Returns its exit code. */
static int wait_foreground(struct process *p)
{
    uint64_t interrupts = tty_interrupt_count();
    bool killed = false;
    int code;
    process_set_foreground(process_pid(p));     /* it gets the keyboard */
    /* Check for Ctrl+C 20 times a second. */
    while (process_wait(p, &code, false, timer_deadline_ms(50)) == -ETIMEDOUT) {
        if (!killed && tty_interrupt_count() != interrupts) {
            kprintf("^C\n");
            process_kill(p);
            killed = true;
        }
    }
    process_set_foreground(0);                  /* the shell gets it back */
    if (code != 0)
        report_exit(p, code);
    process_release(p);
    return code;
}

void cmd_run(const char *args)
{
    char line[SHELL_LINE_MAX];
    strlcpy(line, args, sizeof line);
    const char *words[SPAWN_MAX_ARGS + 1];
    int count = shell_split(line, words, SPAWN_MAX_ARGS + 1);
    if (count <= 0) {
        kprintf("Usage: run <program> [arguments...] [&]   ('programs' lists them)\n");
        return;
    }
    bool background = strcmp(words[count - 1], "&") == 0;
    if (background)
        count--;
    if (count == 0 || count > SPAWN_MAX_ARGS) {
        kprintf("run: %s\n", count == 0 ? "which program?" : "too many arguments");
        return;
    }

    int slot = -1;
    if (background) {
        jobs_reap();
        for (int i = 0; i < MAX_JOBS && slot < 0; i++)
            if (jobs[i] == NULL)
                slot = i;
        if (slot < 0) {
            kprintf("run: already %d background jobs; wait or kill some\n", MAX_JOBS);
            return;
        }
    }

    struct process *p;
    int err = process_spawn_flags(words[0], words, (size_t)count, NULL, shell_cwd(),
                                  background ? 0 : SPAWN_FOREGROUND, &p);
    if (err < 0) {
        kprintf("run: can't start '%s': %s\n", words[0], error_name(err));
        return;
    }
    if (background) {
        jobs[slot] = p;
        kprintf("[%ld] %s started in the background\n", process_pid(p), p->name);
    } else {
        wait_foreground(p);
    }
}

/*
 * `desktop`: start the graphical desktop (user/programs/desktop) and wait
 * for it, like `run desktop` - but if it CRASHES, start it again. The
 * window manager is an ordinary user program: a bug in it must not cost
 * the user the machine. Its programs lose their windows (they are told,
 * and close); the kernel and the files are untouched.
 *
 * A desktop that crashes again and again (3 times within a minute) is
 * broken, not unlucky: then we stop and leave the user at the console.
 * Leaving it normally (Start > Exit to console, Ctrl+Alt+Backspace, Ctrl+C
 * here) is not a crash and ends the command.
 */
#define DESKTOP_MAX_CRASHES   3
#define DESKTOP_CRASH_WINDOW  60000     /* ms */

void cmd_desktop(const char *args)
{
    if (args != NULL && args[0] != '\0') {
        kprintf("Usage: desktop   (start the graphical desktop)\n");
        return;
    }
    uint64_t crashes[DESKTOP_MAX_CRASHES];
    int crash_count = 0;
    for (;;) {
        const char *argv[] = { "desktop" };
        struct process *p;
        int err = process_spawn_flags("desktop", argv, 1, NULL, shell_cwd(), SPAWN_FOREGROUND,
                                      &p);
        if (err < 0) {
            kprintf("desktop: can't start it: %s\n", error_name(err));
            return;
        }
        int code = wait_foreground(p);
        if (!EXIT_IS_CRASH(code))
            return;
        /* Forget crashes older than the window; count this one. */
        uint64_t now = timer_uptime_ms();
        int kept = 0;
        for (int i = 0; i < crash_count; i++)
            if (now - crashes[i] < DESKTOP_CRASH_WINDOW)
                crashes[kept++] = crashes[i];
        crash_count = kept;
        crashes[crash_count++] = now;
        if (crash_count >= DESKTOP_MAX_CRASHES) {
            kprintf("The desktop crashed %d times within a minute: not starting it again.\n"
                    "'log problems' may say why.\n", crash_count);
            return;
        }
        kprintf("The desktop crashed; starting it again...\n");
        thread_sleep_ms(500);       /* let its programs see it go first */
    }
}

void cmd_jobs(const char *args)
{
    (void)args;
    jobs_reap();
    int shown = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i] != NULL) {
            kprintf("[%ld] %s (running)\n", process_pid(jobs[i]), jobs[i]->name);
            shown++;
        }
    }
    if (shown == 0)
        kprintf("No background jobs.\n");
}

void cmd_kill(const char *args)
{
    int64_t pid = 0;
    const char *p = args;
    for (; *p >= '0' && *p <= '9' && pid < 1000000000; p++)
        pid = pid * 10 + (*p - '0');
    if (p == args || *p != '\0') {
        kprintf("Usage: kill <process id>   ('ps' shows them)\n");
        return;
    }
    struct process *target = process_find(pid);
    if (target == NULL) {
        kprintf("kill: no process %ld\n", pid);
        return;
    }
    int err = process_kill(target);
    process_put(target);
    if (err < 0)
        kprintf("kill: process %ld has already finished\n", pid);
    /* A background job reports its end at the next prompt. */
}

void cmd_programs(const char *args)
{
    (void)args;
    size_t count = program_count();
    if (count == 0) {
        kprintf("No programs were loaded by the bootloader.\n");
        return;
    }
    kprintf("Programs (start one with 'run <name>'):\n");
    for (size_t i = 0; i < count; i++)
        kprintf("  %s\n", program_name(i));
}

void jobs_stop_all(void)
{
    enum { MAX_PROCESSES = 128 };
    struct process_info *list = kmalloc(MAX_PROCESSES * sizeof *list);
    if (list == NULL)
        return;
    size_t count = process_snapshot(list, MAX_PROCESSES);
    uint64_t deadline = timer_deadline_ms(2000);
    for (size_t i = 0; i < count; i++) {
        if (list[i].state != PROCESS_ALIVE)
            continue;
        struct process *p = process_find(list[i].pid);
        if (p == NULL)
            continue;
        process_kill(p);
        int code;
        process_wait(p, &code, false, deadline);
        process_put(p);
    }
    kfree(list);
    jobs_reap();
}
