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
 *   "Current password: ", "root's password: ",
 *   "New password: ", "The same again: "    type the matching answer
 *   the command prompt again                done: the line before it is
 *                                           the shell's answer
 *   any other question                      give up (Ctrl+C-like: close)
 *
 * Each answer is typed once: after typing, only text printed later is
 * looked at. A job that takes longer than JOB_TIMEOUT_MS is abandoned.
 * Closing the terminal's handle hangs it up, which ends its shell.
 *
 * PASSWORDS
 * They are copied into this file's buffers for the job's lifetime only
 * and wiped (wipe(), below) the moment they have been typed in, or when
 * the job ends however it ends. The shell
 * itself reads them without echo and never puts them in its history.
 */
#include "settingsapp.h"

#define JOB_TIMEOUT_MS   20000      /* a wrong password takes ~2 s; plenty */
#define TRANSCRIPT_MAX   4096
#define SECRET_MAX       130        /* a password (128) and its newline  */
#define COMMAND_MAX      SHELL_COMMAND_MAX   /* a command line, with its NUL */
/* The longest line typed into the shell: a command or a secret. */
#define TYPED_MAX        (COMMAND_MAX > SECRET_MAX ? COMMAND_MAX : SECRET_MAX)

static struct {
    bool          busy;
    int           handle;           /* the terminal, or -1                 */
    char          command[COMMAND_MAX];
    bool          command_sent;
    char          current[SECRET_MAX], admin[SECRET_MAX], fresh[SECRET_MAX];
    bool          has_current, has_admin, has_fresh;
    char          text[TRANSCRIPT_MAX];     /* what it printed, cleaned   */
    size_t        length;
    size_t        pending;          /* bytes of an unfinished escape code  */
    size_t        seen;             /* text before this has been answered  */
    uint64_t      deadline;
    uint64_t      idle_ms;          /* shell_patience: the deadline moves   */
    shell_done_fn done;
    bool          in_done;          /* calling `done`: the text is valid   */
} job = { .handle = -1 };

/* Overwrite a secret so it doesn't linger in memory. `volatile` stops the
 * compiler from removing the stores as "never read again". */
static void wipe(char *p, size_t n)
{
    volatile char *v = p;
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

static void wipe_all(void)
{
    wipe(job.current, sizeof job.current);
    wipe(job.admin, sizeof job.admin);
    wipe(job.fresh, sizeof job.fresh);
    job.has_current = job.has_admin = job.has_fresh = false;
}

static void keep(char *dst, bool *has, const char *src)
{
    *has = src != NULL;
    if (src != NULL)
        strlcpy(dst, src, SECRET_MAX);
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

int shell_run(const char *command, const char *current, const char *admin, const char *fresh,
              shell_done_fn done)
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
    keep(job.current, &job.has_current, current);
    keep(job.admin, &job.has_admin, admin);
    keep(job.fresh, &job.has_fresh, fresh);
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

/* The job is over: close the terminal (its shell ends), wipe, report. */
static void finish(bool finished, const char *answer)
{
    if (job.handle >= 0)
        handle_close(job.handle);
    job.handle = -1;
    wipe_all();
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

/* Type a line into the shell, as if pasted. Sized for a command as well
 * as a secret (a command once cut at a secret's length lost its end). */
static bool type_line(const char *text)
{
    char line[TYPED_MAX + 1];
    size_t n = strlcpy(line, text, sizeof line - 1);
    if (n > sizeof line - 2)
        n = sizeof line - 2;
    line[n++] = '\n';
    long taken = terminal_write(job.handle, line, n, TERMINAL_INPUT_TEXT);
    wipe(line, sizeof line);
    return taken == (long)n;
}

/* Answer a password question with *secret, once: then it is wiped. */
static bool answer(char *secret, bool *has, bool keep_it)
{
    if (!*has)
        return false;
    bool ok = type_line(secret);
    if (!keep_it) {
        wipe(secret, SECRET_MAX);
        *has = false;
    }
    return ok;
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
        ok = answer(job.current, &job.has_current, false);
        break;
    case PROMPT_ADMIN:
        ok = answer(job.admin, &job.has_admin, false);
        break;
    case PROMPT_NEW:
        ok = answer(job.fresh, &job.has_fresh, true);   /* asked twice */
        break;
    case PROMPT_AGAIN:
        ok = answer(job.fresh, &job.has_fresh, false);
        break;
    case PROMPT_OTHER:
        ok = false;
        break;
    }
    if (!ok) {
        finish(false, "The shell asked something unexpected; nothing was changed.");
        return;
    }
    job.seen = visible;
}
