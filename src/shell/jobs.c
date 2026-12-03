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
#include "proc/process.h"
#include "proc/programs.h"
#include "abi/exceptions.h"
#include "drivers/keyboard.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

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

/*
 * Split `line` into words, in place. Double quotes group words:
 * run args "two words" -> args, two words. Returns the number of words,
 * or -1 if there are too many / a quote isn't closed.
 */
static int split_words(char *line, const char **words, int max)
{
    int count = 0;
    char *p = line;
    for (;;) {
        while (*p == ' ')
            p++;
        if (*p == '\0')
            return count;
        if (count == max)
            return -1;
        if (*p == '"') {
            words[count++] = ++p;
            while (*p && *p != '"')
                p++;
            if (*p != '"')
                return -1;
        } else {
            words[count++] = p;
            while (*p && *p != ' ')
                p++;
            if (*p == '\0')
                return count;
        }
        *p++ = '\0';
    }
}

/* Wait for a foreground program; Ctrl+C kills it. */
static void wait_foreground(struct process *p)
{
    uint64_t interrupts = keyboard_interrupt_count();
    bool killed = false;
    int code;
    process_set_foreground(process_pid(p));     /* it gets the keyboard */
    /* Check for Ctrl+C 20 times a second. */
    while (process_wait(p, &code, false, timer_deadline_ms(50)) == -ETIMEDOUT) {
        if (!killed && keyboard_interrupt_count() != interrupts) {
            kprintf("^C\n");
            process_kill(p);
            killed = true;
        }
    }
    process_set_foreground(0);                  /* the shell gets it back */
    if (code != 0)
        report_exit(p, code);
    process_release(p);
}

void cmd_run(const char *args)
{
    char line[256];
    strlcpy(line, args, sizeof line);
    const char *words[SPAWN_MAX_ARGS + 1];
    int count = split_words(line, words, SPAWN_MAX_ARGS + 1);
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
    int err = process_spawn(words[0], words, (size_t)count, NULL, &p);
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
