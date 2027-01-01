/*
 * shell.c - a hidden shell, for what only the shell can do.
 *
 * Root installs and removes apps (page_apps.c, page_install.c) the way
 * it would in the Terminal: `install ...` and `uninstall ...`, kosh's
 * words for Kondensar's program. Everyone else goes through the root
 * dialog (rootwork.c), and so does a Settings run as administrator,
 * which may start no shell (the root dialog's rules). Accounts and
 * passwords moved to SYS_ACCOUNT and SYS_LOGIN (G8d stage 4,
 * page_users.c), the kernel's name and build to SYS_HWINFO (About;
 * audit 13). The kernel decides who may do what, so the app must not
 * (and can't) go around that. What it does is what the Terminal window
 * does: open a terminal (SYS_TERMINAL_OPEN starts kosh, a program of
 * ours, under every rule we are under), type the command into it and
 * read what it prints. Unix GUIs have long worked this way (a "front
 * end" to passwd), and it means Settings can do exactly what you could
 * do in the Terminal - nothing more.
 *
 * ONE JOB AT A TIME, NEVER BLOCKING
 * A job is a small state machine driven by the window's event loop: the
 * terminal's handle is waited on together with the window's events
 * (wm_wait_event_or), and each time the shell has printed something,
 * shell_poll() reads it and looks at how the output now ENDS:
 *
 *   the command prompt, the first time      type the command
 *   the command prompt again                done: the line before it is
 *                                           the shell's answer
 *   a password question, or any other       give up (Ctrl+C-like: close):
 *                                           root's jobs never need one
 *
 * After the command is typed, only text printed later is looked at. A
 * job that takes longer than JOB_TIMEOUT_MS is abandoned. Closing the
 * terminal's handle hangs it up, which ends its shell.
 *
 * NO PASSWORDS (audit 17, L3). Only root runs jobs here; everyone else
 * asks the root dialog. So no password is ever kept or typed: the
 * answering path the account pages once used is gone with them.
 *
 * KNOWN LIMIT (audit 17, L2; PLAN.md K1605): the prompt is recognised by
 * how the text ends, so an installer line shaped like a prompt at the
 * end of a read could end the job early; the install window checks the
 * kernel's list afterwards, so what it reports stays true.
 */
#include "settingsapp.h"

#define JOB_TIMEOUT_MS   20000      /* an uninstall takes well under it  */
#define TRANSCRIPT_MAX   4096
#define COMMAND_MAX      SHELL_COMMAND_MAX   /* a command line, with its NUL */

static struct {
    bool          busy;
    int           handle;           /* the terminal, or -1                 */
    char          command[COMMAND_MAX];
    bool          command_sent;
    char          text[TRANSCRIPT_MAX];     /* what it printed, cleaned   */
    size_t        length;
    size_t        pending;          /* bytes of an unfinished escape code  */
    size_t        seen;             /* text before this has been answered  */
    uint64_t      deadline;
    uint64_t      idle_ms;          /* shell_patience: the deadline moves   */
    shell_done_fn done;
    bool          in_done;          /* calling `done`: the text is valid   */
} job = { .handle = -1 };

/* Overwrite the transcript when a job ends (it may name an account), so
 * it doesn't linger in memory. `volatile` stops the compiler from
 * removing the stores as "never read again". */
static void wipe(char *p, size_t n)
{
    volatile char *v = p;
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

bool shell_busy(void)
{
    return job.busy;
}

int shell_handle(void)
{
    return job.busy ? job.handle : -1;
}

uint64_t shell_deadline(void)
{
    return job.busy ? job.deadline : UINT64_MAX;
}

int shell_run(const char *command, shell_done_fn done)
{
    if (job.busy)
        return -EBUSY;
    /* Never typed cut short: half a command is another command. */
    if (strlen(command) >= sizeof job.command)
        return -ENAMETOOLONG;
    int handle = terminal_open("/");
    if (handle < 0)
        return handle;
    job.busy = true;
    job.handle = handle;
    strlcpy(job.command, command, sizeof job.command);
    job.command_sent = false;
    job.length = job.pending = job.seen = 0;
    job.deadline = uptime_ms() + JOB_TIMEOUT_MS;
    job.idle_ms = 0;
    job.done = done;
    return 0;
}

void shell_patience(uint64_t idle_ms)
{
    if (!job.busy)
        return;
    job.idle_ms = idle_ms;
    job.deadline = uptime_ms() + idle_ms;
}

const char *shell_text_so_far(size_t *length)
{
    *length = job.busy ? job.length - job.pending : 0;
    return job.text;
}

/* The job is over: close the terminal (its shell ends), report, wipe. */
static void finish(bool finished, const char *answer)
{
    if (job.handle >= 0)
        handle_close(job.handle);
    job.handle = -1;
    job.busy = false;
    /* The transcript is readable (shell_output) during the call only:
     * it may hold what a command printed about an account. */
    job.in_done = true;
    if (job.done != NULL)
        job.done(finished, answer);
    job.in_done = false;
    wipe(job.text, sizeof job.text);
    job.length = job.pending = job.seen = 0;
}

const char *shell_output(size_t *length)
{
    if (!job.in_done) {
        *length = 0;
        return "";
    }
    *length = job.length - job.pending;
    return job.text;
}

/* Type a line into the shell, as if pasted (shell_run refused a command
 * longer than COMMAND_MAX: it is never cut). */
static bool type_line(const char *text)
{
    char line[COMMAND_MAX + 1];
    size_t n = strlcpy(line, text, sizeof line - 1);
    if (n > sizeof line - 2)
        n = sizeof line - 2;
    line[n++] = '\n';
    long taken = terminal_write(job.handle, line, n, TERMINAL_INPUT_TEXT);
    wipe(line, sizeof line);
    return taken == (long)n;
}

void shell_poll(void)
{
    if (!job.busy)
        return;
    /* Read everything there is; keep the end of it if it overflows (the
     * end is what matters: the question or the prompt). */
    for (;;) {
        char buffer[512];
        long n = terminal_read(job.handle, buffer, sizeof buffer);
        if (n < 0) {
            finish(false, "The shell ended unexpectedly.");
            return;
        }
        if (n == 0)
            break;
        if (job.length + (size_t)n > sizeof job.text) {
            size_t drop = job.length + (size_t)n - sizeof job.text;
            if (drop > job.length)
                drop = job.length;
            memmove(job.text, job.text + drop, job.length - drop);
            job.length -= drop;
            job.seen = job.seen > drop ? job.seen - drop : 0;
        }
        memcpy(job.text + job.length, buffer, (size_t)n);
        size_t before = job.length - job.pending;
        size_t cleaned = transcript_clean(job.text + before, job.length + (size_t)n - before,
                                          &job.pending);
        job.length = before + cleaned;
        if (job.idle_ms > 0)
            job.deadline = uptime_ms() + job.idle_ms;   /* it is still working */
    }
    if (uptime_ms() >= job.deadline) {
        finish(false, "The shell did not answer in time.");
        return;
    }

    /* Only what came after the last thing we typed counts. */
    size_t from = job.seen < job.length ? job.seen : job.length;
    size_t visible = job.length - job.pending;
    if (visible <= from)
        return;
    enum prompt p = prompt_at_end(job.text + from, visible - from);
    bool ok = true;
    switch (p) {
    case PROMPT_NONE:
        return;                         /* still printing: wait for more */
    case PROMPT_SHELL:
        if (!job.command_sent) {
            job.command_sent = true;
            ok = type_line(job.command);
            break;
        }
        {
            char result[160];
            transcript_answer(job.text, visible, result, sizeof result);
            finish(true, result);
        }
        return;
    case PROMPT_CURRENT:
    case PROMPT_ADMIN:
    case PROMPT_NEW:
    case PROMPT_AGAIN:
    case PROMPT_OTHER:
        ok = false;                     /* root's jobs are never asked one */
        break;
    }
    if (!ok) {
        finish(false, "The shell asked something unexpected; nothing was changed.");
        return;
    }
    job.seen = visible;
}
