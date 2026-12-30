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
#include "shell/diag_cmds.h"
#include "proc/cred.h"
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
#include "session/session.h"
#include "proc/terminal.h"
#include "security/security.h"
#include "security/apps.h"
#include "proc/signal.h"
#include "proc/console_mode.h"
#include "shell/presses.h"

#define MAX_JOBS SHELL_MAX_JOBS

/* The background jobs are the shell's session's (common.h). */
#define jobs (shell_session()->jobs)

/* "exit code 0", "killed", "crashed: Page fault" */
static void describe_exit(int code, char *text, size_t size)
{
    if (code == 0)
        ksnprintf(text, size, "finished");
    else if (code == EXIT_KILLED)
        ksnprintf(text, size, "was stopped (killed)");
    else if (EXIT_IS_CRASH(code))
        ksnprintf(text, size, "crashed: %s", exception_name_of(EXIT_CRASH_VECTOR(code)));
    else if (EXIT_IS_SIGNAL(code) && EXIT_SIGNAL_NUMBER(code) == SIGINT)
        ksnprintf(text, size, "was stopped (Ctrl+C)");
    else if (EXIT_IS_SIGNAL(code))
        ksnprintf(text, size, "was ended by signal %d", EXIT_SIGNAL_NUMBER(code));
    else
        ksnprintf(text, size, "ended with exit code %d (it reports a problem)", code);
}

/* "[12] hello finished" - a background job, when it ends. */
static void report_exit(struct process *p, int code)
{
    char text[64];
    describe_exit(code, text, sizeof text);
    kprintf("[%ld] %s %s\n", process_pid(p), p->name, text);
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

int jobs_wait_foreground(struct process *p)
{
    return jobs_wait_foreground_watched(p, NULL, NULL);
}

/* Give `p` the keyboard and wait for it; its exit code (`p` is kept). */
static int wait_foreground(struct process *p, bool (*still_ok)(void *), void *argument)
{
    struct terminal *terminal = shell_session()->terminal;
    uint64_t interrupts = shell_break_mark();
    bool killed = false;
    int code;
    /* It gets the keyboard: the console's, or its terminal window's. A
     * window also names its tab after it while it runs (ESC ] 0 ; title
     * BEL; the next prompt names it after the folder again). */
    if (terminal != NULL) {
        kprintf("\x1b]0;%s\x07", p->name);
        terminal_set_foreground(terminal, process_pid(p));
    } else {
        process_set_foreground(process_pid(p));
    }
    /* Check for Ctrl+C (or a closed window) 20 times a second. Each
     * Ctrl+C sends SIGINT to the program that had the keyboard when it
     * was pressed and everything that program started (K3): one with no
     * handler ends, as it always did; one that handles it decides for
     * itself. The third press in a row on the same program kills it
     * outright, and the third since the keyboard was last at rest kills
     * ours (shell/presses.h), so a program that ignores SIGINT can't hold
     * the shell forever. A closed window kills ours at once: nobody is
     * left to see it.
     *
     * Which program (K892): the one with the keyboard AT THE PRESS
     * (terminal_interrupt_holder), not ours and its whole tree as found
     * up to 50 ms later. Ours may be kosh, which handed the keyboard to a
     * program of its own: the press is for that program (kosh signals it
     * too); kosh's background jobs and kosh (which ignores SIGINT) are
     * not the press's, and by the time we look the program may have
     * ended and kosh started the next job - which a Ctrl+C meant for the
     * last one used to kill. A holder outside our tree, or gone, gets
     * nothing. */
    struct press_count presses;
    press_count_start(&presses);
    while (process_wait(p, &code, false, timer_deadline_ms(50)) == -ETIMEDOUT) {
        if (!killed && still_ok != NULL && !still_ok(argument)) {
            process_kill(p);
            killed = true;
        }
        if (killed)
            continue;
        struct terminal *window = shell_session()->terminal;
        if (!shell_break_pressed(interrupts)) {
            int64_t front = window != NULL ? terminal_foreground(window, NULL)
                                           : process_foreground(NULL);
            bool byte = window != NULL
                ? !(console_mode_flags(terminal_console(window)) & CONSOLE_SIGNALS)
                : tty_interrupt_is_a_byte();
            press_count_poll(&presses, front == process_pid(p) || byte);
            continue;
        }
        interrupts = shell_break_mark();
        kprintf("^C\n");
        if (window != NULL && terminal_hung_up(window)) {
            process_kill(p);
            killed = true;
            continue;
        }
        int64_t holder = window != NULL ? terminal_interrupt_holder(window)
                                        : tty_interrupt_holder();
        struct process *target = NULL;
        if (holder == 0 || holder == process_pid(p)) {
            target = p;                 /* ours, or before it had the keyboard */
            holder = process_pid(p);
        } else {
            target = process_find(holder);
            if (target != NULL && !process_descends_from(target, process_pid(p))) {
                process_put(target);
                target = NULL;
            }
        }
        enum press_action action = press_count_press(&presses, holder, process_pid(p));
        if (action == PRESS_KILL_OURS) {
            process_kill(p);            /* whatever had the keyboard */
            killed = true;
        } else if (target != NULL && action == PRESS_KILL_HOLDER) {
            process_kill(target);
        } else if (target != NULL) {
            signal_send_tree(target, SIGINT);
        }                               /* (no target: it ended already) */
        if (target != NULL && target != p)
            process_put(target);
    }
    /* The shell gets it back. */
    if (terminal != NULL)
        terminal_set_foreground(terminal, 0);
    else
        process_set_foreground(0);
    return code;
}

int jobs_wait_foreground_watched(struct process *p, bool (*still_ok)(void *), void *argument)
{
    int code = wait_foreground(p, still_ok, argument);
    if (code != 0)
        report_exit(p, code);
    process_release(p);
    return code;
}

/*
 * A program name with no '/' is /bin's when /bin has it - the spawn looks
 * there first (proc/process.c) - and an installed app of the same name is
 * then never started by it. Installing such a name is refused
 * (apps_begin), so this happens only when a newer Kovalen adds the
 * program after the app was installed: say so, and how to reach the app.
 */
static void note_hidden_app(const char *name)
{
    const void *image;
    size_t size;
    char path[FILE_PATH_MAX];
    if (strchr(name, '/') == NULL && program_find(name, &image, &size) &&
        apps_program_path(name, path))
        kprintf("(/bin/%s runs; the installed app '%s' has the same name: start it with "
                "'run %s')\n", name, name, path);
}

/*
 * Start a program and wait for it (or not, with '&'): `run`, and a
 * program's name typed as a command (K655). Both go through the same
 * spawn, so the same checks decide: the file's r and x for this account,
 * the trusted places, and for an installed app the hash rule (the
 * manifest against the list root's security service keeps; apps.h).
 * `typed` (the name typed, NULL for `run`) only changes the words: no
 * "Started" line and no "finished" line (a command says what it has to
 * say), and messages start with the program's name, not "run:". Returns
 * false only when `typed` and there is no program of that name (the
 * caller says "Unknown command").
 */
static bool run_program(const char *args, const char *typed)
{
    char line[SHELL_LINE_MAX];
    strlcpy(line, args, sizeof line);
    const char *words[SPAWN_MAX_ARGS + 1];
    bool last_plain;
    int count = shell_split_plain(line, words, SPAWN_MAX_ARGS + 1, &last_plain);
    /* The background is a last word '&' typed on its own: a quoted "&",
     * \& or an escaped space before it (a\ & is the one word "a &") make
     * it an argument (security review K721: the raw line's end said
     * background for a\ &, and the real argument was dropped). */
    bool background = count > 0 && last_plain && strcmp(words[count - 1], "&") == 0;
    if (count < 0) {
        kprintf("%s: too many arguments, or a quote that is not closed\n",
                typed != NULL ? typed : "run");
        return true;
    }
    if (count == 0) {
        kprintf("Usage: run <program> [arguments...] [&]   ('programs' lists them)\n");
        return true;
    }
    if (background)
        count--;
    if (count == 0 || count > SPAWN_MAX_ARGS) {
        kprintf("run: %s\n", count == 0 ? "which program?" : "too many arguments");
        return true;
    }
    const char *who = typed != NULL ? words[0] : "run";

    int slot = -1;
    if (background) {
        jobs_reap();
        for (int i = 0; i < MAX_JOBS && slot < 0; i++)
            if (jobs[i] == NULL)
                slot = i;
        if (slot < 0) {
            kprintf("%s: already %d background jobs; wait or kill some\n", who, MAX_JOBS);
            return true;
        }
    }

    struct process *p;
    /* SPAWN_FOREGROUND gives it the CONSOLE's keyboard; in a terminal
     * window, jobs_wait_foreground hands it the window's instead. */
    bool console = shell_session()->terminal == NULL;
    int err = process_spawn_flags(words[0], words, (size_t)count, NULL, shell_cwd(),
                                  background || !console ? 0 : SPAWN_FOREGROUND, &p);
    if (err == -ENOENT && strchr(words[0], '/') == NULL) {
        if (typed != NULL)
            return false;
        kprintf("run: there is no program '%s' ('programs' lists them)\n", words[0]);
        return true;
    }
    char why[288];
    if (err == -EUNTRUSTED && apps_refusal(words[0], why, sizeof why)) {
        kprintf("%s: can't start '%s': %s\n", who, words[0], why);
        return true;
    }
    if (err < 0) {
        kprintf("%s: can't start '%s': %s\n", who, words[0], error_name(err));
        return true;
    }
    note_hidden_app(words[0]);
    if (background) {
        jobs[slot] = p;
        kprintf("[%ld] %s started in the background (process %ld; 'jobs' lists it)\n",
                (long)process_pid(p), p->name, (long)process_pid(p));
        return true;
    }
    /* `run` says it started, then how it ended: a program that prints
     * nothing (or opens a window) still tells whether it worked. A typed
     * command only reports an end that was not a plain success. */
    if (typed == NULL)
        kprintf("Started %s (process %ld)\n", p->name, (long)process_pid(p));
    int code = wait_foreground(p, NULL, NULL);
    if (typed == NULL || code != 0) {
        char text[64];
        describe_exit(code, text, sizeof text);
        kprintf("%s (process %ld) %s\n", p->name, (long)process_pid(p), text);
    }
    process_release(p);
    return true;
}

void cmd_run(const char *args)
{
    run_program(args, NULL);
}

bool jobs_run_typed(const char *name, const char *args)
{
    char line[SHELL_LINE_MAX];
    if ((size_t)ksnprintf(line, sizeof line, "%s%s%s", name, args[0] != '\0' ? " " : "", args)
        >= sizeof line) {
        kprintf("%s: the line is too long (at most %d characters)\n", name, SHELL_LINE_MAX - 1);
        return true;
    }
    return run_program(line, name);
}

/*
 * `desktop`: start the graphical desktop again. At the console this shell
 * ends, still logged in, and the session manager (sessionk) starts the
 * desktop as at the boot - restarted after a crash, given up on if it
 * crashes again and again; when it ends, the console comes back. In the
 * rescue console it runs once, here (session_console_desktop).
 */
void cmd_desktop(const char *args)
{
    if (args != NULL && args[0] != '\0') {
        kprintf("Usage: desktop   (start the graphical desktop)\n");
        return;
    }
    if (shell_session()->terminal != NULL) {
        kprintf("desktop: you are in it already (this is a terminal window)\n");
        return;
    }
    const char *why_not = session_desktop_unavailable();
    if (why_not != NULL) {
        kprintf("desktop: can't start it: %s\n", why_not);
        return;
    }
    session_console_desktop();
}

/* `service ...`: the /bin/service program (initk's services), as `run`
 * would start it. */
void cmd_service(const char *args)
{
    if (args != NULL && strncmp(args, "log", 3) == 0 && (args[3] == ' ' || args[3] == '\0')) {
        shell_service_log(args + 3 + (args[3] == ' '));
        return;
    }
    char line[SHELL_LINE_MAX];
    ksnprintf(line, sizeof line, "service %s", args != NULL ? args : "");
    cmd_run(line);
}

/* `firewall`, `security`, `volume`, `startup`, `kondensar`: their
 * programs, as `run` would start them. The program and the kernel decide
 * who may change what (firewall and security changes: root; volume: the
 * person logged in; startup apps: each person's own list; archives: the
 * file permissions of whoever runs it). */
static void run_named(const char *program, const char *args)
{
    char line[SHELL_LINE_MAX];
    if ((size_t)ksnprintf(line, sizeof line, "%s %s", program, args != NULL ? args : "")
        >= sizeof line) {
        kprintf("%s: the line is too long\n", program);
        return;
    }
    cmd_run(line);
}

void cmd_firewall(const char *args) { run_named("firewall", args); }
void cmd_security(const char *args) { run_named("security", args); }
void cmd_agents(const char *args)   { run_named("agents", args); }
void cmd_volume(const char *args)   { run_named("volume", args); }
void cmd_startup(const char *args)  { run_named("startup", args); }
void cmd_kondensar(const char *args) { run_named("kondensar", args); }

/* `install FILE.kapp`, `uninstall NAME`, `apps`: Kondensar's program,
 * which reads the package with its library (user/programs/kondensar/
 * install.c); the kernel decides (root only; security/apps.c). */
static void run_kapp(const char *command, const char *args)
{
    char line[SHELL_LINE_MAX];
    if ((size_t)ksnprintf(line, sizeof line, "%s %s", command, args != NULL ? args : "") >=
        sizeof line) {
        kprintf("%s: the line is too long\n", command);
        return;
    }
    run_named("kondensar", line);
}

void cmd_install(const char *args)   { run_kapp("install", args); }
void cmd_uninstall(const char *args) { run_kapp("uninstall", args); }
void cmd_apps(const char *args)      { run_kapp("apps", args); }

/* `search WORDS`: the Search app's own index and rules, printed. */
void cmd_search(const char *args)
{
    char line[SHELL_LINE_MAX];
    if ((size_t)ksnprintf(line, sizeof line, "--print %s", args != NULL ? args : "") >= sizeof line) {
        kprintf("search: the line is too long\n");
        return;
    }
    run_named("search", line);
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

/* The process `word` names: a process id, or the running program of that
 * name with the lowest id (`kill netk`). 0 (and said why) if none. */
static int64_t target_pid(const char *command, const char *word)
{
    int64_t pid = 0;
    const char *p = word;
    for (; *p >= '0' && *p <= '9' && pid < 1000000000; p++)
        pid = pid * 10 + (*p - '0');
    if (p != word && *p == '\0')
        return pid;
    if (p != word) {
        kprintf("%s: '%s' is neither a process id nor a name\n", command, word);
        return 0;
    }
    enum { PIECE = 16 };
    struct process_entry *list = kmalloc(PIECE * sizeof *list);
    if (list == NULL) {
        kprintf("%s: out of memory\n", command);
        return 0;
    }
    int64_t after = 0;
    size_t n;
    while (pid == 0 && (n = process_list(list, PIECE, after)) > 0) {
        for (size_t i = 0; i < n && pid == 0; i++)
            if (strcmp(list[i].name, word) == 0 && list[i].state == PROCESS_ENTRY_RUNNING)
                pid = list[i].pid;
        after = list[n - 1].pid;
    }
    kfree(list);
    if (pid == 0)
        kprintf("%s: no running program called %s\n", command, word);
    return pid;
}

/* The process to act on, with a reference; NULL (and said why) if there
 * is none or this account may not touch it: its owner or root only,
 * never process 1 or the security service (S4) - the kernel's rules for
 * programs (process_end, SYS_SCHED), which the shell must not get around. */
static struct process *controllable(const char *command, const char *word)
{
    int64_t pid = target_pid(command, word);
    if (pid == 0)
        return NULL;
    struct process *target = process_find(pid);
    if (target == NULL) {
        kprintf("%s: no process %ld\n", command, pid);
        return NULL;
    }
    struct cred me = cred_current(), owner = process_cred(target);
    if (!cred_is_root(&me) && me.uid != owner.uid) {
        char name[16];
        kprintf("%s: process %ld belongs to %s; only they or root may (try 'sudo %s %s')\n",
                command, pid, account_user_name(owner.uid, name, sizeof name), command, word);
        process_put(target);
        return NULL;
    }
    if (security_process_protected(target) || process_unstoppable(target)) {
        kprintf("%s: process %ld is the security service; nobody may stop or slow it\n",
                command, pid);
        process_put(target);
        return NULL;
    }
    if (process_is_init(target)) {
        kprintf("%s: process %ld is process 1, the service manager; it can't be touched\n",
                command, pid);
        process_put(target);
        return NULL;
    }
    return target;
}

/* `kill [-9] PID|NAME`: a polite stop (SIGTERM; killed if it hasn't
 * ended after the grace period), or with -9 at once. */
void cmd_kill(const char *args)
{
    while (*args == ' ')
        args++;
    bool force = false;
    if (strncmp(args, "-9 ", 3) == 0 || strncmp(args, "-KILL ", 6) == 0) {
        force = true;
        args += args[1] == '9' ? 3 : 6;
    } else if (strncmp(args, "-TERM ", 6) == 0) {
        args += 6;
    }
    while (*args == ' ')
        args++;
    if (*args == '\0' || strchr(args, ' ') != NULL) {
        kprintf("Usage: kill [-9] <process id or name>   ('ps' shows them; -9: at once, "
                "without letting it finish)\n");
        return;
    }
    struct process *target = controllable("kill", args);
    if (target == NULL)
        return;
    int64_t pid = process_pid(target);
    /* Our own background jobs, always (as a program may always end its
     * children); anything else only from the console or a window in the
     * foreground (process_end's rule again). */
    bool own_job = false;
    for (int i = 0; i < MAX_JOBS; i++)
        own_job |= jobs[i] == target;
    if (!own_job && !shell_window_may_act("kill")) {
        process_put(target);
        return;
    }
    char name[PROGRAM_NAME_MAX];
    strlcpy(name, target->name, sizeof name);
    int err = force ? process_kill(target) : signal_polite_stop(target, 0);
    process_put(target);
    if (err < 0)
        kprintf("kill: process %ld (%s) has already finished\n", pid, name);
    else if (force)
        kprintf("Process %ld (%s) was stopped at once.\n", pid, name);
    else
        kprintf("Asked process %ld (%s) to stop ('kill -9 %ld' if it doesn't).\n", pid, name,
                pid);
    /* A background job reports its end at the next prompt. */
}

static const char *const priority_names[] = { "idle", "low", "normal", "high" };

/* `nice PID|NAME [idle|low|normal|high]`: show or change its priority.
 * Raising one above normal is root's (SYS_SCHED's rule). */
void cmd_nice(const char *args)
{
    char line[SHELL_LINE_MAX];
    strlcpy(line, args, sizeof line);
    char *word = line;
    while (*word == ' ')
        word++;
    char *level = word;
    while (*level != '\0' && *level != ' ')
        level++;
    if (*level == ' ') {
        *level++ = '\0';
        while (*level == ' ')
            level++;
    }
    if (*word == '\0') {
        kprintf("Usage: nice <process id or name> [idle|low|normal|high]   (high: root only)\n");
        return;
    }
    int want = -1;
    if (*level != '\0') {
        for (int i = 0; i < 4; i++)
            if (strcmp(level, priority_names[i]) == 0)
                want = i;
        if (want < 0) {
            kprintf("nice: the levels are idle, low, normal and high\n");
            return;
        }
    }
    if (want < 0) {                     /* show it: anyone may look */
        int64_t pid = target_pid("nice", word);
        struct process *p = pid != 0 ? process_find(pid) : NULL;
        if (pid != 0 && p == NULL)
            kprintf("nice: no process %ld\n", pid);
        if (p == NULL)
            return;
        uint8_t now = process_priority(p);
        kprintf("Process %ld (%s) runs at %s priority.\n", pid, p->name,
                now < 4 ? priority_names[now] : "an unknown");
        process_put(p);
        return;
    }
    struct process *target = controllable("nice", word);
    if (target == NULL)
        return;
    struct cred me = cred_current();
    int err = want > (int)SCHED_PRIORITY_NORMAL && !cred_is_root(&me)
                  ? -EPERM : process_set_priority(target, (uint8_t)want);
    int64_t pid = process_pid(target);
    char name[PROGRAM_NAME_MAX];
    strlcpy(name, target->name, sizeof name);
    process_put(target);
    if (err == -EPERM)
        kprintf("nice: only root may raise a program above normal (try 'sudo nice %s high')\n",
                word);
    else if (err < 0)
        kprintf("nice: process %ld (%s): %s\n", pid, name, error_name(err));
    else
        kprintf("Process %ld (%s) runs at %s priority now.\n", pid, name, priority_names[want]);
}

static void suspend_or_resume(const char *command, const char *args, bool suspend)
{
    while (*args == ' ')
        args++;
    if (*args == '\0' || strchr(args, ' ') != NULL) {
        kprintf("Usage: %s <process id or name>\n", command);
        return;
    }
    struct process *target = controllable(command, args);
    if (target == NULL)
        return;
    int64_t pid = process_pid(target);
    char name[PROGRAM_NAME_MAX];
    strlcpy(name, target->name, sizeof name);
    int err = process_set_suspended(target, suspend);
    process_put(target);
    if (err < 0)
        kprintf("%s: process %ld (%s): %s\n", command, pid, name, error_name(err));
    else if (suspend)
        kprintf("Process %ld (%s) is suspended: it uses no processor time until "
                "'resume %ld'.\n", pid, name, pid);
    else
        kprintf("Process %ld (%s) runs again.\n", pid, name);
}

void cmd_suspend(const char *args)
{
    suspend_or_resume("suspend", args, true);
}

void cmd_resume(const char *args)
{
    suspend_or_resume("resume", args, false);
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

void jobs_release_all(void)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i] == NULL)
            continue;
        process_kill(jobs[i]);
        int code;
        process_wait(jobs[i], &code, false, timer_deadline_ms(2000));
        process_release(jobs[i]);
        jobs[i] = NULL;
    }
}

void jobs_stop_all(void)
{
    /* Politely first, as other systems do: every program gets SIGTERM
     * at once (one that handles it can save its work), they share one
     * SIGNAL_GRACE_MS wait, and only those still running are killed. A
     * program without a SIGTERM handler - most today - ends at once. */
    enum { MAX_PROCESSES = 128 };
    struct process_info *list = kmalloc(MAX_PROCESSES * sizeof *list);
    if (list == NULL)
        return;
    size_t count = process_snapshot(list, MAX_PROCESSES);
    for (size_t i = 0; i < count; i++) {
        struct process *p = list[i].state == PROCESS_ALIVE ? process_find(list[i].pid) : NULL;
        if (p == NULL)
            continue;
        /* Process 1 and the security service stay: nobody stops them, and
         * waiting for them below would only cost the grace period. */
        if (process_unstoppable(p))
            list[i].state = PROCESS_ZOMBIE;     /* skipped by the passes below */
        else
            signal_polite_stop(p, 0);
        process_put(p);
    }
    uint64_t deadline = timer_deadline_ms(SIGNAL_GRACE_MS);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < count; i++) {
            if (list[i].state != PROCESS_ALIVE)
                continue;
            struct process *p = process_find(list[i].pid);
            if (p == NULL)
                continue;
            if (pass == 1)
                process_kill(p);        /* ignored its SIGTERM */
            int code;
            process_wait(p, &code, false, deadline);
            process_put(p);
        }
        deadline = timer_deadline_ms(2000);
    }
    kfree(list);
    jobs_reap();
}

/*
 * `config ...`: the settings tool (user/programs/config.c) - a program, so
 * this is just `run config ...` without having to type `run`.
 */
void cmd_config(const char *args)
{
    char line[SHELL_LINE_MAX];
    if ((size_t)ksnprintf(line, sizeof line, "config %s", args) >= sizeof line) {
        kprintf("config: the line is too long\n");
        return;
    }
    cmd_run(line);
}
