/*
 * run.c - running a parsed line (kosh.h).
 *
 * A PIPELINE  `a < in | b | c >> log`
 *   Each program is started with PROCESS_SPAWN (abi/process.h), its
 *   standard input and output being a pipe end or an opened file, and the
 *   environment of kosh's variables. kosh closes its own copies of every
 *   pipe end right after, so a reader sees the end of its input when its
 *   writer ends, and a writer whose reader ended gets SIGPIPE.
 *
 * THE FOREGROUND (interactive kosh only)
 *   The first program of a foreground pipeline gets the keyboard
 *   (SYS_CONSOLE_MODE's CONSOLE_FOREGROUND_SET, G8d): it reads what is
 *   typed and may set the console's mode. When it ends the kernel gives
 *   the keyboard back to kosh by itself. Meanwhile kosh sleeps on the
 *   programs' handles and a Ctrl+C watch (CONSOLE_INTERRUPT_WATCH, K1081;
 *   it looked 20 times a second), as the kernel's shell does
 *   (shell/jobs.c): each press sends SIGINT to the job - the program with
 *   the keyboard and everything it started (CONSOLE_FOREGROUND_SIGNAL),
 *   and the pipeline's other programs - and the third press in a row ends
 *   them outright, so a program that ignores SIGINT can't hold the shell.
 *   A closed terminal window ends them at once.
 *
 * BACKGROUND JOBS  `a &`
 *   Started without the keyboard, marked as a background job
 *   (PROCESS_SPAWN_BACKGROUND, K1066): though kosh holds the foreground,
 *   the job and everything it starts are not in it, so reading the
 *   console waits until it is given (the kernel's rule) and the keyboard
 *   can't be grabbed (SYS_INPUT_OPEN). Listed by `jobs`, reported when
 *   they end (before the next prompt), and ended when kosh ends.
 *
 * FINDING A PROGRAM BY NAME (K655; security/shell_names.h)
 *   A name with no '/' is, in this order: a built-in (builtins.c); one of
 *   kosh's words for another program (`renamed`, below); a program in
 *   /bin; an installed app of that name (/InstalledApps/NAME, its
 *   program). The last two are the kernel's own lookup in PROCESS_SPAWN
 *   (proc/process.c), so an app's command passes exactly the checks
 *   `run` makes: r and x for this account on the file opened, the hash
 *   rule (the app as installed, by the list root's security service
 *   keeps), its network line. kosh adds no rule of its own and can't
 *   skip one. The installer keeps apps off /bin's names and kosh's
 *   (apps_begin), so a name means one thing; for an app installed under
 *   one of them earlier:
 *     - a word and an app of the same name: refused, naming both (the
 *       two are different programs; kosh won't guess which was meant);
 *     - /bin and an app: /bin's runs (the system wins, as the kernel's
 *       lookup has it), and kosh says which app is not run and its path.
 *   A built-in is the shell itself and always wins.
 *
 * Exit codes ($?): the last program's; 127 no such program, 126 it can't
 * be started, 2 a line kosh refused (also an ambiguous name), 1 a
 * redirection that failed.
 */
#include "kosh.h"
#include "abi/exceptions.h"
#include "security/apps.h"              /* APPS_MAX */
#include "security/shell_names.h"

/* start_program's answer for a name that means two things (reported). */
#define KOSH_AMBIGUOUS  (-((int64_t)1 << 40))

/*
 * The installed apps, kept (audit 16, L4; K1446). The list is up to
 * APPS_MAX records (about 57 KB) copied out of the kernel; every bare
 * command and every Tab at the start of a command used to ask for it
 * again. The kernel gives no change counter for it (SECURITY_APP_LIST
 * has no generation, and security_app.h is a locked interface), so the
 * answer - a failed one too - is kept for KOSH_APPS_KEEP_MS: an app
 * installed or removed meanwhile is seen at most that late. Nothing
 * depends on the copy being fresh for safety: the kernel looks up a bare
 * name in /bin and its own list at every start and checks the app's
 * files (apps.c), so a stale copy only changes kosh's notes (an app
 * hidden by /bin, a changed app) and Tab's offers, for at most 2 s.
 */
#define KOSH_APPS_KEEP_MS  2000u

static struct security_app app_list[APPS_MAX];
static size_t app_count;
static uint64_t app_list_at;            /* uptime_ms of the fetch; 0 never */

const struct security_app *installed_apps(size_t *count)
{
    uint64_t now = uptime_ms();
    if (app_list_at == 0 || now - app_list_at >= KOSH_APPS_KEEP_MS) {
        long n = security_apps(app_list, APPS_MAX);
        app_count = n > 0 ? (size_t)(n < APPS_MAX ? n : APPS_MAX) : 0;
        app_list_at = now != 0 ? now : 1;
    }
    *count = app_count;
    return app_list;
}

bool installed_app(const char *name, char *path)
{
    size_t count;
    const struct security_app *apps = installed_apps(&count);
    for (size_t i = 0; i < count; i++) {
        /* The kernel fills both (NUL-ended); a cut path is no answer. */
        if (strcmp(apps[i].name, name) != 0)
            continue;
        return (size_t)snprintf(path, FILE_PATH_MAX, "%s/%s", apps[i].path, apps[i].program) <
               FILE_PATH_MAX;
    }
    return false;
}

static struct kosh_script script;      /* big: not on the stack */

void describe_exit(int code, char *out, size_t size)
{
    if (code == 0)
        snprintf(out, size, "finished");
    else if (code == EXIT_KILLED)
        snprintf(out, size, "was stopped (killed)");
    else if (EXIT_IS_CRASH(code))
        snprintf(out, size, "crashed: %s", exception_name_of((uint64_t)EXIT_CRASH_VECTOR(code)));
    else if (EXIT_IS_SIGNAL(code) && EXIT_SIGNAL_NUMBER(code) == SIGINT)
        snprintf(out, size, "was stopped (Ctrl+C)");
    else if (EXIT_IS_SIGNAL(code))
        snprintf(out, size, "was ended by signal %d", EXIT_SIGNAL_NUMBER(code));
    else if (code == EXIT_OUT_OF_MEMORY)
        snprintf(out, size, "ran out of memory");
    else
        snprintf(out, size, "ended with exit code %d", code);
}

/* $? for an exit code: the code itself if it fits 0-255 as Unix shells
 * show it, else 128 + the signal (killed: 137), as sh does. */
static int status_of(int code)
{
    if (code >= 0 && code <= 255)
        return code;
    if (EXIT_IS_SIGNAL(code))
        return 128 + EXIT_SIGNAL_NUMBER(code);
    if (code == EXIT_KILLED)
        return 128 + SIGKILL;
    return 255;
}

/* Something abnormal the person should hear of, even with no output. */
static bool worth_reporting(int code)
{
    return code == EXIT_KILLED || EXIT_IS_CRASH(code) || code == EXIT_OUT_OF_MEMORY ||
           (EXIT_IS_SIGNAL(code) && EXIT_SIGNAL_NUMBER(code) != SIGINT &&
            EXIT_SIGNAL_NUMBER(code) != SIGPIPE);
}

/* ------------------------------------------------------- one program -- */

struct started {
    int64_t pid;
    int     handle;                     /* process handle, -1 when done */
    int     code;
    const char *name;
};

static void close_if(int *handle)
{
    if (*handle >= 0)
        handle_close(*handle);
    *handle = -1;
}

/* Open a redirection's file: '<' for reading; '>' made empty, '>>' added
 * to (both created if missing, with the account's usual permissions). */
static int open_redirection(const char *path, bool input, bool append)
{
    unsigned flags = input ? FILE_READ
                           : FILE_WRITE | FILE_CREATE | (append ? FILE_APPEND : FILE_TRUNCATE);
    int h = file_open(path, flags);
    if (h < 0)
        kosh_error("kosh: can't %s '%s': %s", input ? "read" : "write to", path,
                   error_name(-h));
    return h;
}

/*
 * Command names that are words of another program, as the kernel's shell
 * had them (shell/jobs.c, shell/hw_cmds.c): `install X` runs `kondensar
 * install X`; `search WORDS` prints the Search app's answers instead of
 * opening its window; `hw [PARTS]` and `boot` print parts of the System
 * Monitor's report (`hw` alone: the board). A name typed with a '/' is
 * never renamed.
 */
static const struct {
    const char *name, *program;
    const char *words[2];               /* put after the program's name   */
    const char *alone;                  /* added when nothing else is typed */
} renamed[] = {
    { "install",   "kondensar", { "install",   NULL   }, NULL    },
    { "uninstall", "kondensar", { "uninstall", NULL   }, NULL    },
    { "apps",      "kondensar", { "apps",      NULL   }, NULL    },
    { "search",    "search",    { "--print",   NULL   }, NULL    },
    { "hw",        "sysmon",    { "--print",   NULL   }, "board" },
    { "boot",      "sysmon",    { "--print",   "boot" }, NULL    },
};

bool renamed_match_shared_list(void)
{
    static const char *const shared[] = { KOSH_WORD_NAMES };
    size_t count = sizeof renamed / sizeof renamed[0];
    if (count != sizeof shared / sizeof shared[0])
        return false;
    for (size_t i = 0; i < count; i++)
        if (strcmp(renamed[i].name, shared[i]) != 0 || !shell_name_reserved(renamed[i].name))
            return false;
    return true;
}

/* Start one program. Its pid, or a negative error (already reported). */
static int64_t start_program(const char *const *argv, size_t argc, int input, int output,
                             bool background, struct process_spawned *out)
{
    /* Up to three more words than the parser can make (KOSH_WORDS_MAX),
     * plus the NULL a reader of argv may expect. */
    const char *with_words[KOSH_WORDS_MAX + 4];
    bool bare = strchr(argv[0], '/') == NULL;
    char app[FILE_PATH_MAX];
    bool is_app = bare && installed_app(argv[0], app);
    if (bare) {
        for (size_t i = 0; i < sizeof renamed / sizeof renamed[0]; i++) {
            if (strcmp(argv[0], renamed[i].name) != 0)
                continue;
            if (is_app) {
                kosh_error("kosh: '%s' means two things: kosh's '%s' (it runs '%s %s') and the "
                           "installed app '%s'. Type '%s %s ...' or '%s ...' to say which",
                           argv[0], argv[0], renamed[i].program, renamed[i].words[0],
                           argv[0], renamed[i].program, renamed[i].words[0], app);
                return KOSH_AMBIGUOUS;
            }
            if (argc > KOSH_WORDS_MAX) {
                kosh_error("kosh: '%s' has too many words", argv[0]);
                return -E2BIG;
            }
            size_t n = 0;
            with_words[n++] = renamed[i].program;
            for (size_t w = 0; w < 2 && renamed[i].words[w] != NULL; w++)
                with_words[n++] = renamed[i].words[w];
            if (argc == 1 && renamed[i].alone != NULL)
                with_words[n++] = renamed[i].alone;
            for (size_t w = 1; w < argc; w++)
                with_words[n++] = argv[w];
            with_words[n] = NULL;
            argv = with_words;
            argc = n;
            break;
        }
    }
    size_t env_count;
    const char *const *env = vars_environment(&env_count);
    struct process_spawn_env request = {
        .spawn = {
            .program = (uint64_t)(uintptr_t)argv[0],
            .argv = (uint64_t)(uintptr_t)argv,
            .argc = argc,
            .cwd = 0,
            .std = { input, output, PIPE_SPAWN_INHERIT },
            /* A background job is marked as one (K1066): the kernel
             * then keeps it and what it starts out of our foreground -
             * no reading the lines typed at our prompt, no keyboard grab
             * - though kosh, its parent, holds the foreground. */
            .flags = PROCESS_SPAWN_ENVIRONMENT | (background ? PROCESS_SPAWN_BACKGROUND : 0),
            .uid = PROCESS_SPAWN_SAME_ACCOUNT,
            .gid = PROCESS_SPAWN_SAME_ACCOUNT,
        },
        .envp = (uint64_t)(uintptr_t)env,
        .envc = env_count,
    };
    int64_t pid = process_spawn(&request.spawn, out);
    if (pid >= 0) {
        /* /bin's ran (the kernel looks there first): the app is not. */
        struct file_info info;
        char system[FILE_PATH_MAX];
        if (is_app && (size_t)snprintf(system, sizeof system, "/bin/%s", argv[0]) <
                          sizeof system && file_stat(system, &info) == 0)
            kosh_error("kosh: %s runs; the installed app '%s' has the same name: type '%s' "
                       "to start it", system, argv[0], app);
        return pid;
    }
    if (pid == -EUNTRUSTED && is_app)
        kosh_error("kosh: can't start '%s': the installed app is not as it was installed (the "
                   "hash rule refused it). 'apps check %s' shows what changed; install it "
                   "again", argv[0], argv[0]);
    else if (pid == -ENOENT && strchr(argv[0], '/') == NULL)
        kosh_error("kosh: there is no program '%s' (type 'help' to see what there is)",
                   argv[0]);
    else if (pid == -ENOENT)
        kosh_error("kosh: there is no program at '%s'", argv[0]);
    else if (pid == -E2BIG)
        kosh_error("kosh: can't start '%s': its arguments and variables are too long",
                   argv[0]);
    else
        kosh_error("kosh: can't start '%s': %s", argv[0], error_name((int)-pid));
    return pid;
}

/* ---------------------------------------------------------- waiting -- */

static int64_t console_call(unsigned op, uint64_t argument)
{
    return syscall3(SYS_CONSOLE_MODE, op, argument, 0);
}

/* Collect `s` if its handle says it ended. True when it has. */
static bool collect(struct started *s)
{
    if (s->handle < 0)
        return true;
    int code = 0;
    int64_t r = wait_child_no_hang(s->pid, &code);
    if (r == -EAGAIN)
        return false;
    s->code = r >= 0 ? code : EXIT_KILLED;      /* -ECHILD can't happen: ours */
    close_if(&s->handle);
    return true;
}

/* A Ctrl+C watch for count `mark` (CONSOLE_INTERRUPT_WATCH, K1081), or
 * -1 when there can't be one (no free handle, the console gone): the wait
 * then looks every 50 ms, as before. */
static int open_watch(int64_t mark)
{
    if (mark < 0)
        return -1;
    int64_t h = console_call(CONSOLE_INTERRUPT_WATCH, (uint64_t)mark);
    return h < 0 ? -1 : (int)h;
}

/* Wait until every program of a foreground pipeline has ended, minding
 * Ctrl+C (above). The last one's exit code. Event-driven (K1081): the
 * wait sleeps on the programs' handles and a Ctrl+C watch together, so
 * a shell waiting for a long program never wakes until something
 * happens (it looked 20 times a second). */
static int wait_pipeline(struct started *programs, size_t count)
{
    bool watch = kosh.interactive;
    int64_t mark = watch ? console_call(CONSOLE_INTERRUPTS, 0) : 0;
    int watcher = watch ? open_watch(mark) : -1;
    unsigned presses = 0;
    bool killed = false;
    for (;;) {
        struct handle_wait items[KOSH_COMMANDS_MAX + 1];
        size_t n = 0;
        for (size_t i = 0; i < count; i++)
            if (!collect(&programs[i]))
                items[n++] = (struct handle_wait){ .handle = programs[i].handle,
                                                   .wanted = HANDLE_READABLE };
        if (n == 0)
            break;
        /* The watch only until the programs are killed: after that it
         * would stay ready (a hang-up) and the wait would spin. */
        bool watching = watcher >= 0 && !killed;
        if (watching)
            items[n++] = (struct handle_wait){ .handle = watcher, .wanted = HANDLE_READABLE };
        long r = handle_wait(items, n, watching || !watch || killed ? TIMEOUT_FOREVER : 50);
        if (r < 0 && r != -EINTR && r != -ETIMEDOUT && r != -EAGAIN) {
            /* Can't wait: don't spin. Collect them the slow way. */
            for (size_t i = 0; i < count; i++)
                if (programs[i].handle >= 0) {
                    wait_child(programs[i].pid, &programs[i].code);
                    close_if(&programs[i].handle);
                }
            break;
        }
        if (!watch || killed)
            continue;
        int64_t now = console_call(CONSOLE_INTERRUPTS, 0);
        bool hung_up = now == -EPIPE;
        if (!hung_up && (now < 0 || now == mark))
            continue;
        mark = now;
        if (watcher >= 0) {                     /* ready for good: a new one */
            handle_close(watcher);
            watcher = hung_up ? -1 : open_watch(mark);
        }
        if (!hung_up)
            printf("^C\n");
        if (hung_up || ++presses >= 3) {
            for (size_t i = 0; i < count; i++)
                if (programs[i].handle >= 0)
                    kill(programs[i].pid);
            killed = true;
        } else {
            console_call(CONSOLE_FOREGROUND_SIGNAL, SIGINT);
            for (size_t i = 1; i < count; i++)
                if (programs[i].handle >= 0)
                    signal_send(programs[i].pid, SIGINT);
        }
    }
    if (watcher >= 0)
        handle_close(watcher);
    return programs[count - 1].code;
}

/* ------------------------------------------------------- background -- */

static void job_text(struct kosh_job *job, const struct kosh_script *s,
                     const struct kosh_pipeline *pl)
{
    size_t used = 0;
    job->text[0] = '\0';
    for (unsigned c = 0; c < pl->command_count; c++) {
        const struct kosh_command *command = &s->commands[pl->first_command + c];
        for (unsigned w = 0; w < command->word_count; w++) {
            const char *word = kosh_argv(s, command)[w];
            const char *join = c > 0 && w == 0 ? " | " : used > 0 ? " " : "";
            size_t room = sizeof job->text - used;
            size_t want = strlen(join) + strlen(word);
            if (want >= room) {
                if (room > 4)
                    strlcpy(job->text + sizeof job->text - 4, "...", 4);
                return;
            }
            snprintf(job->text + used, room, "%s%s", join, word);
            used += want;
        }
    }
}

static struct kosh_job *new_job(void)
{
    for (size_t i = 0; i < KOSH_JOBS_MAX; i++)
        if (!kosh.jobs[i].used) {
            memset(&kosh.jobs[i], 0, sizeof kosh.jobs[i]);
            kosh.jobs[i].used = true;
            kosh.jobs[i].number = ++kosh.next_job_number;
            return &kosh.jobs[i];
        }
    return NULL;
}

void jobs_reap(bool report)
{
    for (size_t i = 0; i < KOSH_JOBS_MAX; i++) {
        struct kosh_job *job = &kosh.jobs[i];
        if (!job->used)
            continue;
        bool all = true;
        for (unsigned p = 0; p < job->count; p++) {
            if (job->handles[p] < 0)
                continue;
            int code = 0;
            int64_t r = wait_child_no_hang(job->pids[p], &code);
            if (r == -EAGAIN) {
                all = false;
                continue;
            }
            if (p + 1 == job->count)
                job->last_code = r >= 0 ? code : EXIT_KILLED;
            handle_close(job->handles[p]);
            job->handles[p] = -1;
        }
        if (!all)
            continue;
        if (report) {
            char how[64];
            describe_exit(job->last_code, how, sizeof how);
            char text[SAFE_NAME_SIZE(sizeof job->text)];
            safe_text(job->text, text, sizeof text);    /* as text (K1445) */
            printf("[%u] %s: %s\n", job->number, text, how);
        }
        job->used = false;
    }
}

void jobs_stop_all(void)
{
    for (size_t i = 0; i < KOSH_JOBS_MAX; i++) {
        struct kosh_job *job = &kosh.jobs[i];
        if (!job->used)
            continue;
        for (unsigned p = 0; p < job->count; p++)
            if (job->handles[p] >= 0) {
                kill(job->pids[p]);
                int code;
                wait_child(job->pids[p], &code);
                handle_close(job->handles[p]);
                job->handles[p] = -1;
            }
        job->used = false;
    }
}

/* -------------------------------------------------------- a pipeline -- */

static int run_assignments(const struct kosh_command *c)
{
    for (unsigned w = 0; w < c->word_count; w++) {
        const char *word = kosh_argv(&script, c)[w];
        size_t name_length;
        if (!kosh_is_assignment(word, &name_length))
            return 2;                   /* the parser said it was: can't be */
        int err = vars_set(word, name_length, word + name_length + 1);
        if (err < 0) {
            kosh_error("kosh: can't set %.*s: %s", (int)name_length, word,
                       err == -E2BIG ? "the variables are full (16 KiB, 256 of them)"
                                     : error_name(-err));
            return 1;
        }
    }
    return 0;
}

static int run_pipeline(const struct kosh_pipeline *pl)
{
    const struct kosh_command *first = &script.commands[pl->first_command];

    /* NAME=value alone: set variables. Mixed with a command it is refused
     * (sh would set them for that one program only - a subtlety not
     * kept; set them first, on their own). */
    for (unsigned c = 0; c < pl->command_count; c++) {
        const struct kosh_command *command = &script.commands[pl->first_command + c];
        bool any = false;
        for (unsigned w = 0; w < command->word_count; w++)
            any |= kosh_is_assignment(kosh_argv(&script, command)[w], NULL);
        if (command->assignments) {
            if (pl->command_count > 1 || pl->background || command->input || command->output) {
                kosh_error("kosh: NAME=value must be a command of its own");
                return 2;
            }
            return run_assignments(command);
        }
        if (any && kosh_is_assignment(kosh_argv(&script, command)[0], NULL)) {
            kosh_error("kosh: NAME=value must be a command of its own (set it first, then "
                       "run the program)");
            return 2;
        }
    }

    /* A built-in runs inside kosh: alone, in the foreground, unredirected. */
    if (builtin_exists(kosh_argv(&script, first)[0])) {
        if (pl->command_count > 1 || pl->background || first->input || first->output) {
            kosh_error("kosh: '%s' is part of the shell: it can't be used with |, <, > "
                       "or &", kosh_argv(&script, first)[0]);
            return 2;
        }
        int code = 0;
        builtin_run(kosh_argv(&script, first), first->word_count, &code);
        return code;
    }
    for (unsigned c = 1; c < pl->command_count; c++) {
        const char *name = kosh_argv(&script, &script.commands[pl->first_command + c])[0];
        if (builtin_exists(name)) {
            kosh_error("kosh: '%s' is part of the shell: it can't be used with |", name);
            return 2;
        }
    }

    struct kosh_job *job = NULL;
    if (pl->background) {
        jobs_reap(kosh.interactive);
        job = new_job();
        if (job == NULL) {
            kosh_error("kosh: already %d background jobs; wait for some or end them",
                       KOSH_JOBS_MAX);
            return 1;
        }
    }

    /* The prompt's mode given back before a foreground program starts,
     * not after: the program finds the terminal as nobody set it, and a
     * musl program takes its line mode with echo from that (depth 0;
     * audit 13: seen once every terminal ran kosh - musl programs read
     * raw keys, without echo, kosh's mode). The prompt sets its own mode
     * again before it reads (main.c). */
    if (kosh.interactive && !pl->background)
        console_call(CONSOLE_MODE_GIVE_BACK, 0);

    struct started programs[KOSH_COMMANDS_MAX];
    size_t count = 0;
    int previous_read = -1;             /* the pipe from the program before */
    int failed = 0;
    for (unsigned c = 0; c < pl->command_count; c++) {
        const struct kosh_command *command = &script.commands[pl->first_command + c];
        int input = previous_read, output = -1, next_read = -1;
        previous_read = -1;
        bool last = c + 1 == pl->command_count;
        if (command->input != NULL && input < 0) {
            input = open_redirection(command->input, true, false);
            if (input < 0)
                failed = 1;
        }
        if (!failed && command->output != NULL) {
            output = open_redirection(command->output, false, command->append);
            if (output < 0)
                failed = 1;
        } else if (!failed && !last) {
            int ends[2];
            int err = pipe_create(ends, 0);
            if (err < 0) {
                kosh_error("kosh: can't make a pipe: %s", error_name(-err));
                failed = 1;
            } else {
                output = ends[1];
                next_read = ends[0];
            }
        }
        struct process_spawned spawned = { .handle = -1 };
        int64_t pid = -1;
        if (!failed) {
            pid = start_program(kosh_argv(&script, command), command->word_count,
                                input >= 0 ? input : PIPE_SPAWN_INHERIT,
                                output >= 0 ? output : PIPE_SPAWN_INHERIT, pl->background,
                                &spawned);
            if (pid < 0)
                failed = pid == -ENOENT ? 127 : pid == KOSH_AMBIGUOUS ? 2 : 126;
        }
        close_if(&input);
        close_if(&output);
        if (failed) {
            close_if(&next_read);
            break;
        }
        programs[count++] = (struct started){
            .pid = pid, .handle = spawned.handle, .code = 0,
            .name = kosh_argv(&script, command)[0],
        };
        previous_read = next_read;
    }
    close_if(&previous_read);

    if (pl->background) {
        if (count == 0) {
            job->used = false;
            return failed;
        }
        job->count = (unsigned)count;
        for (size_t i = 0; i < count; i++) {
            job->pids[i] = programs[i].pid;
            job->handles[i] = programs[i].handle;
        }
        job_text(job, &script, pl);
        if (kosh.interactive)
            printf("[%u] %lld\n", job->number, (long long)programs[count - 1].pid);
        return failed;
    }
    if (count == 0)
        return failed;

    /* The keyboard to the first program; its name on the window's tab. */
    if (kosh.interactive) {
        if (kosh.in_terminal) {
            /* The name as typed may hold any byte: none ends the title or
             * starts another code (K1445). */
            char title[FILE_PATH_MAX];
            strlcpy(title, programs[0].name, sizeof title);
            safe_text_in_place(title);
            printf("\x1b]0;%s\x07", title);
        }
        console_call(CONSOLE_FOREGROUND_SET, (uint64_t)programs[0].pid);
    }
    int code = wait_pipeline(programs, count);
    if (kosh.interactive)
        console_call(CONSOLE_FOREGROUND_SET, (uint64_t)getpid());   /* surely back */
    for (size_t i = 0; i < count; i++) {
        if (!worth_reporting(programs[i].code))
            continue;
        char how[64];
        describe_exit(programs[i].code, how, sizeof how);
        kosh_error("%s (process %lld) %s", programs[i].name, (long long)programs[i].pid, how);
    }
    return failed ? failed : code;
}

/* ------------------------------------------------------------ a line -- */

int run_line(const char *line)
{
    struct kosh_parse_error error;
    if (kosh_parse(line, &script, vars_lookup, NULL, &error) < 0) {
        if (kosh.interactive && error.offset < 200) {
            /* Point at it: the prompt is not counted, so show the line. */
            kosh_error("kosh: %s", error.message);
            kosh_error("  %s", line);
            kosh_error("  %*s^", (int)error.offset, "");
        } else {
            kosh_error("kosh: %s (at character %zu)", error.message, error.offset + 1);
        }
        kosh.last_code = 2;
        return 2;
    }
    int code = kosh.last_code;
    unsigned count = script.pipeline_count;
    for (unsigned i = 0; i < count && !kosh.ended; i++) {
        if (i > 0) {
            enum kosh_join join = script.pipelines[i - 1].next;
            if ((join == KOSH_AND && code != 0) || (join == KOSH_OR && code == 0))
                continue;
            /* Fill the variables in again: `A=1; prog $A` and `prog; x=$?`
             * see what the parts before them did, as in sh. Values never
             * change the line's shape (no word splitting), but a variable
             * that is now empty may leave a command with nothing to run:
             * the line is then refused from here on. */
            if (kosh_parse(line, &script, vars_lookup, NULL, &error) < 0 ||
                script.pipeline_count != count) {
                kosh_error("kosh: %s (at character %zu, after the variables changed)",
                           error.message != NULL ? error.message : "the line changed shape",
                           error.offset + 1);
                kosh.last_code = 2;
                return 2;
            }
        }
        code = status_of(run_pipeline(&script.pipelines[i]));
        kosh.last_code = code;
    }
    return code;
}
