/*
 * main.c - kosh, Kovalen's shell, as a program (kosh.h; G8d).
 *
 *   kosh                 interactive when its input is the keyboard: a
 *                        prompt, line editing (lib/line_edit.c, shared
 *                        with the kernel), history, Tab completion, jobs;
 *                        otherwise it reads lines from its input (a pipe
 *                        or a file) and runs each, without a prompt
 *   kosh -c 'LINE'       run one line and end with its exit code
 *   kosh --selftest      check itself (variables, the parser, built-ins)
 *
 * THE PROMPT is the kernel shell's, so nothing that reads it changes:
 * "NAME@kovalen:FOLDER> " ('#' for root), green or red, and in a terminal
 * window first the two codes the Terminal names its tab after and opens
 * new tabs and Files with (ESC ] 7 ; file://kovalen/... BEL, ESC ] 0 ;
 * folder BEL).
 *
 * AT THE PROMPT the console is in raw mode without signals: kosh edits the
 * line itself, and Ctrl+C is a byte that throws the line away (as in sh).
 * While a program runs, the console is back in its normal mode and that
 * program has the keyboard (run.c).
 */
#include "kosh.h"
#include "command.h"          /* command_run_capture (the selftest) */
#include "security/shell_names.h"
#include "lib/line_edit.h"

struct kosh kosh;

/* --------------------------------------------------------- messages -- */

void kosh_error(const char *format, ...)
{
    /* A name inside the message is shown as text (K1445, audit 16 L3): no
     * control byte of a hostile name reaches the terminal - nor, inside a
     * %s, a carriage return or line break that would overwrite the line
     * or forge another (review of K1430, L1). */
    char safe[SAFE_NAME_SIZE(512)];
    va_list args;
    va_start(args, format);
    size_t n = safe_vformat(safe, sizeof safe - 1, format, args);
    va_end(args);
    safe[n++] = '\n';
    /* Handle 2 when it was redirected (abi/pipe.h): the errors go where
     * whoever started kosh asked. Otherwise the console, like the rest. */
    if (file_write(2, safe, n) < 0)
        console_write(safe, n);
}

void kosh_refresh_cwd(void)
{
    if (getcwd(kosh.cwd, sizeof kosh.cwd) < 0)
        strlcpy(kosh.cwd, "/", sizeof kosh.cwd);
}

/* ------------------------------------------------------------ prompt -- */

/* The folder for the Terminal's codes: ' ', '%' and control bytes as %XX
 * in the URL; control bytes, C1 controls and bytes that aren't UTF-8 as
 * '?' in the title (they would end it, or start another code: K1445). */
static void tell_terminal_where(void)
{
    char url[FILE_PATH_MAX * 3 + 1], title[FILE_PATH_MAX];
    size_t n = 0, t = 0;
    for (const char *p = kosh.cwd; *p && n + 4 < sizeof url; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= ' ' || c == '%' || c == 0x7F) {
            static const char hex[] = "0123456789ABCDEF";
            url[n++] = '%';
            url[n++] = hex[c >> 4];
            url[n++] = hex[c & 15];
        } else {
            url[n++] = (char)c;
        }
        if (t + 1 < sizeof title)
            title[t++] = c < ' ' || c == 0x7F ? '?' : (char)c;
    }
    url[n] = '\0';
    title[t] = '\0';
    safe_text_in_place(title);          /* the C1 controls too (K1445) */
    printf("\x1b]7;file://kovalen%s\x07\x1b]0;%s\x07", url, title);
}

static void prompt(void)
{
    if (kosh.in_terminal)
        tell_terminal_where();
    bool root = kosh.me.uid == 0;
    /* The folder's name as text (K1445): a folder named with terminal
     * codes would otherwise run them at every prompt. */
    static char cwd[SAFE_NAME_SIZE(FILE_PATH_MAX)];
    safe_name(kosh.cwd, cwd, sizeof cwd);
    printf("%s%s@kovalen:%s%s \x1b[97m", root ? "\x1b[91m" : "\x1b[92m", kosh.me.name,
           cwd, root ? "#" : ">");
}

static void prompt_again(void *context)
{
    (void)context;
    prompt();
}

static void echo(const char *text, size_t length, void *context)
{
    (void)context;
    console_write(text, length);
}

/* -------------------------------------------------------- completion -- */

/* Offer every name in folder `dir` that could complete `word` (whose
 * folder part is word[0..name_from)). */
static void offer_folder(struct line_completion *c, const char *word, size_t name_from,
                         bool programs_only)
{
    char dir[FILE_PATH_MAX];
    if (name_from == 0) {
        strlcpy(dir, programs_only ? "/bin" : ".", sizeof dir);
    } else {
        if (name_from >= sizeof dir)
            return;
        memcpy(dir, word, name_from);
        dir[name_from] = '\0';
        if (dir[0] == '~' && (name_from == 1 || dir[1] == '/'))
            return;                     /* the editor's word is literal */
    }
    int h = file_open(dir, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return;
    struct file_entry entry;
    char text[LINE_HISTORY_WIDTH];
    while (dir_read(h, &entry) > 0) {
        if (entry.name[0] == '.' && word[name_from] != '.')
            continue;                   /* hidden unless asked for */
        bool folder = entry.type == FILE_TYPE_DIR;
        if (programs_only && folder)
            continue;
        /* A name with terminal codes in it is never typed into the line
         * (the editor would echo its bytes raw; K1445): type it by hand
         * if it is really wanted - `ls` shows it escaped. */
        if (!safe_name_is_plain(entry.name))
            continue;
        if (snprintf(text, sizeof text, "%.*s%s", (int)name_from, word, entry.name) >=
            sizeof text)
            continue;
        line_completion_offer(c, text, name_from, folder);
    }
    handle_close(h);
}

static void complete(struct line_completion *c, const char *line, size_t word_start,
                     void *context)
{
    (void)context;
    /* The first word of a command: after the start, |, ;, & (skipping
     * blanks) - a program or a built-in; any other word: a path. */
    size_t i = word_start;
    while (i > 0 && (line[i - 1] == ' ' || line[i - 1] == '\t'))
        i--;
    bool command = i == 0 || line[i - 1] == '|' || line[i - 1] == ';' || line[i - 1] == '&';
    const char *word = c->word;
    const char *slash = strrchr(word, '/');
    size_t name_from = slash != NULL ? (size_t)(slash - word) + 1 : 0;
    if (command && slash == NULL) {
        for (size_t b = 0; builtin_names[b] != NULL; b++)
            line_completion_offer(c, builtin_names[b], 0, false);
        offer_folder(c, word, 0, true);
        /* Installed apps start by their names too (run.c, K655). */
        size_t count = 0;
        const struct security_app *apps = installed_apps(&count);
        for (size_t a = 0; a < count; a++)
            line_completion_offer(c, apps[a].name, 0, false);
        return;
    }
    /* help's word (K1786): the groups, the commands and the built-ins,
     * from the same index `help` reads - no folder listed. */
    size_t from = i;                    /* the start of this command's words */
    while (from > 0 && line[from - 1] != '|' && line[from - 1] != ';' && line[from - 1] != '&')
        from--;
    while (line[from] == ' ' || line[from] == '\t')
        from++;
    if (slash == NULL && i == from + 4 && strncmp(line + from, "help", 4) == 0) {
        /* `help WORD`: the word right after a first word "help". */
        for (int g = HELP_GROUP_NONE + 1; g < HELP_GROUP_COUNT; g++)
            line_completion_offer(c, help_group_name((enum help_group)g), 0, false);
        size_t count = 0;
        const struct command_index_entry *index = command_index_list(&count);
        for (size_t k = 0; k < count; k++)
            line_completion_offer(c, index[k].name, 0, false);
        for (size_t b = 0; builtin_names[b] != NULL; b++)
            line_completion_offer(c, builtin_names[b], 0, false);
        line_completion_offer(c, "--all", 0, false);
        return;
    }
    offer_folder(c, word, name_from, false);
}

/* ------------------------------------------------------ reading lines -- */

static struct line_history history;
static struct line_completion completion;

/* Raw at the prompt: every key as typed, nothing echoed by the console
 * (the editor echoes), Ctrl+C a byte. */
static void prompt_mode(void)
{
    struct console_mode raw = { .flags = 0, .min = 1, .time = 0 };
    console_mode(CONSOLE_MODE_SET, &raw);
}

/* One typed line into `line`. false when the input is gone (the window
 * closed). */
static bool read_typed_line(char *line, size_t capacity)
{
    const struct line_edit_io io = {
        .write = echo, .complete = complete, .completion = &completion,
        .prompt = prompt_again,
    };
    for (;;) {
        prompt_mode();
        prompt();
        struct line_editor editor;
        line_edit_start(&editor, line, capacity, &history, &io);
        for (;;) {
            char c;
            long n = console_read(&c, 1);
            if (n <= 0) {
                if (n == -EINTR)
                    continue;
                printf("\x1b[0m\n");
                return false;           /* -EPIPE: the window is gone */
            }
            if (c == 3) {               /* Ctrl+C: forget this line */
                printf("^C\x1b[0m\n");
                break;
            }
            enum line_edit_result r = line_edit_feed(&editor, c);
            if (r == LINE_EDIT_DONE) {
                printf("\x1b[0m");      /* the program's output: plain */
                return true;
            }
            /* LINE_EDIT_END_OF_INPUT (Ctrl+D on an empty line): the
             * kernel shell ignored it, and so does kosh - 'exit' ends. */
        }
    }
}

/* One line from a pipe or a file. 1: a line; 0: the end; -1: a line too
 * long, -2: a line holding a NUL byte (skipped, reported: as a C string
 * it would run cut short - "rm a\0 b" as "rm a"; audit 16, L7). */
static int read_piped_line(char *line, size_t capacity)
{
    static char buffer[4096];
    static size_t have, at;
    static bool ended;
    size_t length = 0;
    bool too_long = false, nul = false;
    for (;;) {
        if (at == have) {
            if (ended)
                break;
            long n = console_read(buffer, sizeof buffer);
            if (n == -EINTR)
                continue;
            if (n <= 0) {
                ended = true;
                break;
            }
            have = (size_t)n;
            at = 0;
        }
        char c = buffer[at++];
        if (c == '\n') {
            line[length] = '\0';
            return too_long ? -1 : nul ? -2 : 1;
        }
        if (c == '\0')
            nul = true;
        if (length + 1 < capacity)
            line[length++] = c;
        else
            too_long = true;
    }
    if (length == 0 && !too_long && !nul)
        return 0;
    line[length] = '\0';                /* a last line without '\n' */
    return too_long ? -1 : nul ? -2 : 1;
}

/* --------------------------------------------------------- self test -- */

/* How many running processes are named `name`. */
static size_t processes_named(const char *name)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    long n = process_list(list, PROCESS_LIST_MAX);
    size_t found = 0;
    for (long i = 0; i < n; i++)
        if (list[i].state == PROCESS_ENTRY_RUNNING && strcmp(list[i].name, name) == 0)
            found++;
    return found;
}

/* Does the file hold `text` (somewhere in its first 4 KiB)? */
static bool file_says(const char *path, const char *text)
{
    static char data[4096];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    long n = file_read(h, data, sizeof data - 1);
    handle_close(h);
    if (n < 0)
        return false;
    data[n] = '\0';
    return strstr(data, text) != NULL;
}

static int failures;
#define CHECK(c) do { if (!(c)) { printf("kosh selftest: line %d: %s\n", __LINE__, #c); \
                                  failures++; } } while (0)

static int selftest(void)
{
    kosh.interactive = false;
    /* Variables: set, read, replace, unset; the limits. */
    CHECK(run_line("KOSH_A=one KOSH_B='two words'") == 0);
    CHECK(vars_get("KOSH_A", 6) != NULL && strcmp(vars_get("KOSH_A", 6), "one") == 0);
    CHECK(strcmp(vars_get("KOSH_B", 6), "two words") == 0);
    CHECK(run_line("KOSH_A=$KOSH_B") == 0 && strcmp(vars_get("KOSH_A", 6), "two words") == 0);
    CHECK(run_line("unset KOSH_A KOSH_B") == 0 && vars_get("KOSH_A", 6) == NULL);
    CHECK(run_line("unset 9x") == 1);
    static char big[KOSH_VARS_BYTES];
    memset(big, 'x', sizeof big - 1);
    CHECK(vars_set("KOSH_BIG", 8, big) == -E2BIG);
    /* $? and refusals. */
    CHECK(run_line("echo 'never") == 2 && kosh.last_code == 2);
    CHECK(run_line("KOSH_C=$?") == 0 && strcmp(vars_get("KOSH_C", 6), "2") == 0);
    /* Each part of a line is filled in just before it runs, as in sh. */
    CHECK(run_line("KOSH_H=first; KOSH_I=$KOSH_H") == 0 &&
          strcmp(vars_get("KOSH_I", 6), "first") == 0);
    CHECK(run_line("kosh -c 'exit 4'; KOSH_J=$?") == 0 && strcmp(vars_get("KOSH_J", 6), "4") == 0);
    CHECK(run_line("KOSH_D=1 kosh-no-such") == 2);
    CHECK(run_line("cd | x") == 2);
    /* Programs: one that isn't there, && and || after it. */
    CHECK(run_line("kosh-no-such-program") == 127);
    CHECK(run_line("kosh-no-such-program || KOSH_E=ran") == 0 &&
          vars_get("KOSH_E", 6) != NULL);
    CHECK(run_line("kosh-no-such-program && KOSH_F=ran") == 127 && vars_get("KOSH_F", 6) == NULL);
    /* A renamed command reaches its program's word: `uninstall` with no
     * name is Kondensar's usage refusal, not "no program". */
    CHECK(run_line("uninstall > /tmp/kosh-selftest.out") == 2);
    CHECK(run_line("/bin/uninstall") == 127);
    /* Its names are the installer's list (security/shell_names.h, K655). */
    CHECK(renamed_match_shared_list());
    for (size_t i = 0; builtin_names[i] != NULL; i++)
        CHECK(shell_name_reserved(builtin_names[i]));
    CHECK(!shell_name_reserved("kosh") && !shell_name_reserved("c") && !shell_name_reserved(""));
    /* A quoted path with spaces is one argument (K655): `args` exits
     * with its argc. */
    CHECK(run_line("args '/tmp/My files/a b.txt' > /tmp/kosh-selftest.out") == 2);
    CHECK(file_says("/tmp/kosh-selftest.out", "argv[1] = \"/tmp/My files/a b.txt\"\n"));
    CHECK(run_line("args \"/tmp/My files/a b.txt\" --out=\"/tmp/x y\" c\\ d "
                   "> /tmp/kosh-selftest.out") == 4);
    CHECK(file_says("/tmp/kosh-selftest.out", "argv[1] = \"/tmp/My files/a b.txt\"\n"
                                              "argv[2] = \"--out=/tmp/x y\"\n"
                                              "argv[3] = \"c d\"\n"));
    /* cd: there and back, a file, nowhere. */
    char start[FILE_PATH_MAX];
    strlcpy(start, kosh.cwd, sizeof start);
    CHECK(run_line("cd /bin") == 0 && strcmp(kosh.cwd, "/bin") == 0);
    CHECK(run_line("cd -") == 0 && strcmp(kosh.cwd, start) == 0);
    CHECK(run_line("cd /bin/kosh") == 1 && strcmp(kosh.cwd, start) == 0);
    CHECK(run_line("cd /kosh-nowhere") == 1);
    /* K1445 (audit 16, L3): a name in kosh's own message is text - the
     * terminal never gets its codes (ESC, BEL, a C1 CSI). */
    {
        static char out[1024];
        const char *argv[] = { "kosh", "-c", "cd '/kosh-\x1b]0;kt\x07\xc2\x9b" "2J'" };
        CHECK(command_run_capture(argv, 3, out, sizeof out) == 1);
        CHECK(strchr(out, 0x1b) == NULL && strchr(out, 0x07) == NULL &&
              strstr(out, "\xc2\x9b") == NULL);
        CHECK(strstr(out, "cd: /kosh-\\x1b]0;kt\\x07\\u009b2J: there is no such folder") != NULL);
    }
    /* Redirection: into a file, then from it (kosh itself reads it). */
    CHECK(run_line("kosh -c 'KOSH_G=1' > /tmp/kosh-selftest.out") == 0);
    CHECK(run_line("kosh < /tmp/kosh-selftest.out") == 0);
    CHECK(run_line("kosh -c 'exit 7'") == 7);
    CHECK(run_line("kosh -c 'exit 7' || kosh -c 'exit 3'") == 3);
    CHECK(run_line("kosh -c 'exit 300'") == 2);
    file_delete("/tmp/kosh-selftest.out");
    /* Audit 16, L7: a piped line with a NUL byte is skipped and said, not
     * run cut short ("exit 3\0..." would end it with 3). */
    static const char nul_lines[] = "KOSH_N=1\nexit 3\0 more\n";
    CHECK(file_save_atomic("/tmp/kosh-selftest.in", nul_lines, sizeof nul_lines - 1) == 0);
    CHECK(run_line("kosh < /tmp/kosh-selftest.in") == 2);
    file_delete("/tmp/kosh-selftest.in");
    /* Audit 16, L1: `kosh -c` ends its background jobs as it ends. */
    size_t sleeping = processes_named("sleep");
    CHECK(run_line("kosh -c 'sleep 300 &'") == 0);
    CHECK(processes_named("sleep") == sleeping);
    /* The kernel's job-control rules (abi/syscall.h, SYS_CONSOLE_MODE):
     * nobody to give the keyboard to, a signal to a foreground kosh never
     * handed over, a signal that is not allowed, a handle given. */
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SET, 0, 0) == -ESRCH);
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SET, 0x7fffffffffffull, 0) == -EPERM);
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SIGNAL, SIGINT, 0) == -EPERM);
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SIGNAL, SIGPIPE, 0) == -EINVAL);
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SIGNAL, 1ull << 40, 0) == -EINVAL);
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_INTERRUPTS, 0, 1) == -EINVAL);
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_INTERRUPTS, 0, 0) >= 0);
    /* The Ctrl+C watch (K1081): a handle given, a count no console can
     * have; then one for the count now - not ready until a press. */
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_INTERRUPT_WATCH, 0, 1) == -EINVAL);
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_INTERRUPT_WATCH, 1ull << 63, 0) == -EINVAL);
    int64_t presses = syscall3(SYS_CONSOLE_MODE, CONSOLE_INTERRUPTS, 0, 0);
    int64_t watch = presses >= 0 ? syscall3(SYS_CONSOLE_MODE, CONSOLE_INTERRUPT_WATCH,
                                            (uint64_t)presses, 0) : -1;
    CHECK(watch >= 0);
    if (watch >= 0) {
        struct handle_wait item = { .handle = (int)watch, .wanted = HANDLE_READABLE };
        CHECK(handle_wait(&item, 1, 0) == 0);           /* nothing yet */
        handle_close((int)watch);
        /* A count that is not the console's: ready at once. */
        watch = syscall3(SYS_CONSOLE_MODE, CONSOLE_INTERRUPT_WATCH, (uint64_t)presses + 1, 0);
        CHECK(watch >= 0);
        if (watch >= 0) {
            item.handle = (int)watch;
            item.ready = 0;
            CHECK(handle_wait(&item, 1, 0) == 1 && (item.ready & HANDLE_READABLE));
            handle_close((int)watch);
        }
    }
    /* K1786: help by group. Every command in the index answers --help
     * with exit 0 and the group the index gives it (the index is made
     * from each command's .group line at build time; this is where the
     * two are checked against each other, on the real programs). */
    {
        static char out[32768];
        size_t count = 0;
        const struct command_index_entry *index = command_index_list(&count);
        CHECK(count >= 60);
        for (size_t i = 0; i < count; i++) {
            const char *argv[] = { index[i].name, "--help" };
            int r = command_run_capture(argv, 2, out, sizeof out);
            char want[64];
            snprintf(want, sizeof want, "\nGroup: %s ", help_group_name(index[i].group));
            if (r != 0 || strstr(out, want) == NULL) {
                printf("kosh selftest: '%s --help' gave exit %d, %s\n", index[i].name, r,
                       strstr(out, want) == NULL ? "not its group" : "its group");
                failures++;
            }
            if (i > 0)
                CHECK(strcmp(index[i - 1].name, index[i].name) < 0);    /* sorted */
            CHECK(command_index_find(index[i].name) == &index[i]);
        }
        CHECK(command_index_find("kosh-no-such") == NULL && command_index_find("") == NULL);
        /* The forms of help, as a person types them. */
        const char *plain[] = { "kosh", "-c", "help" };
        CHECK(command_run_capture(plain, 3, out, sizeof out) == 0);
        CHECK(strstr(out, "Commands by group") != NULL && strstr(out, "  files       ") != NULL &&
              strstr(out, " find ") != NULL && strstr(out, "  system      ") != NULL &&
              strstr(out, " status ") != NULL && strstr(out, "other programs in /bin") != NULL);
        const char *group[] = { "kosh", "-c", "help files" };
        CHECK(command_run_capture(group, 3, out, sizeof out) == 0);
        CHECK(strstr(out, "files: files and folders") != NULL && strstr(out, " find") != NULL &&
              strstr(out, " ls ") != NULL && strstr(out, "status") == NULL);
        const char *one[] = { "kosh", "-c", "help find" };
        CHECK(command_run_capture(one, 3, out, sizeof out) == 0);
        CHECK(strstr(out, "Usage: find [PATH...]") != NULL &&
              strstr(out, "Group: files") != NULL);
        const char *builtin[] = { "kosh", "-c", "help cd" };
        CHECK(command_run_capture(builtin, 3, out, sizeof out) == 0 &&
              strstr(out, "cd is built into kosh") != NULL);
        const char *all[] = { "kosh", "-c", "help --all" };
        CHECK(command_run_capture(all, 3, out, sizeof out) == 0);
        CHECK(strstr(out, "Other programs in /bin") != NULL && strstr(out, " kosh") != NULL &&
              strstr(out, "  files       ") != NULL);
        const char *program[] = { "kosh", "-c", "help kosh" };
        CHECK(command_run_capture(program, 3, out, sizeof out) == 0 &&
              strstr(out, "not one of the commands") != NULL);
        const char *nothing[] = { "kosh", "-c", "help kosh-no-such" };
        CHECK(command_run_capture(nothing, 3, out, sizeof out) == 1 &&
              strstr(out, "no command, group or built-in called kosh-no-such") != NULL);
        const char *two[] = { "kosh", "-c", "help a b" };
        CHECK(command_run_capture(two, 3, out, sizeof out) == 2);
        const char *dash[] = { "kosh", "-c", "help -x" };
        CHECK(command_run_capture(dash, 3, out, sizeof out) == 2);
        /* A name's terminal codes are text in help's answer (K1445). */
        const char *codes[] = { "kosh", "-c", "help 'x\x1b[2J'" };
        CHECK(command_run_capture(codes, 3, out, sizeof out) == 1 && strchr(out, 0x1b) == NULL);
        /* Tab after "help fi": the group "files" and the command "find",
         * from the same index (no folder read). */
        static struct line_completion tab;
        memset(&tab, 0, sizeof tab);
        strlcpy(tab.word, "fi", sizeof tab.word);
        tab.word_length = 2;
        complete(&tab, "help fi", 5, NULL);
        CHECK(tab.count == 2);
        memset(&tab, 0, sizeof tab);
        strlcpy(tab.word, "--a", sizeof tab.word);
        tab.word_length = 3;
        complete(&tab, "ls; help --a", 9, NULL);
        CHECK(tab.count == 1 && strncmp(tab.common, "--all", 5) == 0);
    }
    if (failures == 0)
        printf("kosh selftest: all checks passed\n");
    return failures == 0 ? 0 : 1;
}

/* root's password still the encrypted homes' recovery key (a login used
 * it to open them): said at every start of a root shell until it is
 * changed, as the console's shell does (shell/homes_cmds.c). Only root
 * may ask (DISK_HOMES_STATUS); anyone else is never told. */
static void remind_of_recovery_key(void)
{
    struct disk_homes_status st;
    if (kosh.me.uid != 0 || disk_homes_status(&st) < 0 ||
        !(st.flags & DISK_HOMES_ROOT_IS_KEY))
        return;
    printf("\x1b[91mroot's password is still the RECOVERY KEY (a login used it to open the "
           "homes).\x1b[0m\nChoose a new one now with 'passwd'. Until you do, this reminder "
           "comes at every login.\n\n");
}

/* -------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    /* The environment follows the arguments on the start stack
     * (abi/program.h, proc/environment.h). */
    vars_init(argv + argc + 1);
    if (identity(&kosh.me) < 0)
        strlcpy(kosh.me.name, "?", sizeof kosh.me.name);
    kosh_refresh_cwd();
    vars_set("PWD", 3, kosh.cwd);

    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    if (argc == 3 && strcmp(argv[1], "-c") == 0) {
        kosh.interactive = false;
        int code = run_line(argv[2]);
        /* Its background jobs end with it, as the other two ways' do
         * (run.c): a `kosh -c 'x &'` left x running, adopted by process 1
         * and seen by no `jobs` (audit 16, L1). */
        jobs_stop_all();
        return code;
    }
    if (argc != 1) {
        kosh_error("Usage: kosh [-c 'LINE' | --selftest]   (no arguments: read lines)");
        return 2;
    }

    struct console_info info;
    bool have_info = syscall1(SYS_CONSOLE_INFO, &info) == 0;
    kosh.interactive = have_info && !(info.flags & CONSOLE_INFO_INPUT_REDIRECTED);
    kosh.in_terminal = have_info && (info.flags & CONSOLE_INFO_WINDOW);

    static char line[KOSH_LINE_MAX + 1];
    if (!kosh.interactive) {
        /* Lines from a pipe or a file: each run in turn, no prompt. */
        int r;
        while (!kosh.ended && (r = read_piped_line(line, sizeof line)) != 0) {
            if (r == -2) {
                kosh_error("kosh: a line holding a NUL byte was skipped");
                kosh.last_code = 2;
                continue;
            }
            if (r < 0) {
                kosh_error("kosh: a line longer than %d bytes was skipped", KOSH_LINE_MAX);
                kosh.last_code = 2;
                continue;
            }
            run_line(line);
            jobs_reap(false);
        }
        jobs_stop_all();
        return kosh.ended ? kosh.exit_code : kosh.last_code;
    }

    /* Interactive. kosh keeps running through Ctrl+C: SIGINT is ignored
     * here (its programs get it, run.c). */
    struct signal_action ignore = { .handler = SIGNAL_IGNORE };
    signal_action(SIGINT, &ignore, NULL);
    printf("Kovalen shell. Type 'help' to see what you can do, 'exit' to close.\n\n");
    remind_of_recovery_key();
    while (!kosh.ended) {
        jobs_reap(true);
        if (!read_typed_line(line, sizeof line))
            break;                      /* the window is gone */
        run_line(line);
    }
    jobs_stop_all();
    return kosh.ended ? kosh.exit_code : 0;
}
