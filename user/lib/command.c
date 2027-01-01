/*
 * command.c - what every command in /bin shares (command.h): options,
 * buffered output, the JSON writer, and failures said with their reason.
 *
 * The reasons are the kernel shell's (src/shell/common.c, explain()),
 * found here from user space with the calls any program may make: stat
 * along the path for "there is no /a/b" and "/a is a file, not a
 * folder"; the owner and mode of the folder in the way for "permission
 * denied"; the disk list (DISK_LIST: anyone) for why a disk is
 * read-only. The kernel shell also read an ext4 volume's own reason from
 * the driver; that is in the log, and the message says so.
 */
#include "command.h"
#include "json_text.h"
#include "fileops/fileops.h"
#include "lib/errno.h"
#include "lib/time.h"
#include "abi/disk.h"
#include "lib/safe_name.h"

/* ------------------------------------------------------------ output -- */

void command_flush(struct command *c)
{
    size_t done = 0;
    while (done < c->used && !c->out_failed) {
        long n = console_write(c->out + done, c->used - done);
        if (n <= 0) {
            c->out_failed = true;       /* stop writing, either way */
            /* The reader went away (-EPIPE, or nothing taken): quiet, as
             * a pipe into `head` should be. Anything else - standard
             * output is a file on a full disk (-ENOSPC), a failing one
             * (-EIO) - is a failure the exit code must tell (audit 16,
             * M1): command_end says it and gives 1. */
            if (n < 0 && n != -EPIPE && c->out_error == 0)
                c->out_error = (int)n;
        } else {
            done += (size_t)n;
        }
    }
    c->used = 0;
}

void command_write(struct command *c, const void *data, size_t size)
{
    const char *p = data;
    while (size > 0) {
        if (c->used == sizeof c->out)
            command_flush(c);
        size_t n = sizeof c->out - c->used;
        if (n > size)
            n = size;
        memcpy(c->out + c->used, p, n);
        c->used += n;
        p += n;
        size -= n;
    }
}

/*
 * THE TERMINAL SEES TEXT, NEVER COMMANDS (audit 16, L3; K1445). A name
 * from a disk or a program may hold terminal control bytes (ESC, BEL, the
 * C1 controls): printed raw inside a message - "Deleted NAME", "can't
 * open NAME", a disk's label - it would clear the screen, draw a fake
 * prompt or set the Terminal's title. So every line the commands print
 * with command_print and command_would, every error line, and every
 * question they ask go through safe_text (lib/safe_name.h): line breaks,
 * carriage returns and tabs stay, anything else a terminal could act on
 * is written as \xHH or \u00HH. And (review of K1430, L1) those lines
 * are formatted with safe_vformat: the format's own line breaks stay, but
 * a carriage return, line break or tab inside a %s or %c - a name - is
 * written as \x0d, \x0a, \x09, so a file named "x\rDeleted 0 files"
 * can't overwrite its line or forge another. A command's own multi-line
 * text (its help, a report the kernel wrote) goes through
 * command_print_text, which keeps its layout. What a command hands on as
 * data - cat's bytes, echo's words, `clip > FILE` - goes through
 * command_write, raw; the JSON escapes its own strings.
 */
static size_t safe_line(const char *text, char *out, size_t size)
{
    return safe_text(text, out, size);
}

/* A line of at most 1024 bytes before escaping (a longer one is cut). */
#define LINE_MAX_SAFE SAFE_NAME_SIZE(1024)

void command_would(struct command *c, const char *format, ...)
{
    va_list args;
    if (!c->json) {
        char safe[LINE_MAX_SAFE];
        va_start(args, format);
        size_t n = safe_vformat(safe, sizeof safe, format, args);
        va_end(args);
        command_write(c, safe, n);
        command_write(c, "\n", 1);
        return;
    }
    char text[1024];
    va_start(args, format);
    size_t n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (n >= sizeof text)
        n = sizeof text - 1;
    text[n] = '\0';
    /* Inside the JSON (audit 16, M4: the plain line used to land in the
     * middle of it): an element of the array being written, or the
     * object's "would". */
    if (c->depth > 0 && c->closer[c->depth - 1] == ']') {
        json_object(c, NULL);
        json_string(c, "would", text);
        json_end_object(c);
    } else {
        json_string(c, "would", text);
    }
}

void command_print(struct command *c, const char *format, ...)
{
    char safe[LINE_MAX_SAFE];
    va_list args;
    va_start(args, format);
    size_t n = safe_vformat(safe, sizeof safe, format, args);     /* cut if longer */
    va_end(args);
    command_write(c, safe, n);
}

void command_print_text(struct command *c, const char *text)
{
    char safe[LINE_MAX_SAFE];
    size_t length = strlen(text);
    /* A piece at a time, never inside a UTF-8 character (a continuation
     * byte 10xxxxxx doesn't start one). */
    while (length > 0) {
        size_t take = length < 1024 ? length : 1024;
        while (take < length && take > 1 && ((unsigned char)text[take] & 0xC0) == 0x80)
            take--;
        char piece[1025];
        memcpy(piece, text, take);
        piece[take] = '\0';
        command_write(c, safe, safe_line(piece, safe, sizeof safe));
        text += take;
        length -= take;
    }
}

int command_print_secret(struct command *c, const char *text)
{
    command_flush(c);                   /* the lines keep their order */
    size_t length = strlen(text), done = 0;
    while (done < length) {
        long n = syscall3(SYS_CONSOLE_WRITE, text + done, length - done,
                          CONSOLE_WRITE_SCREEN_ONLY);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EPIPE;
        done += (size_t)n;
    }
    return 0;
}

/* Text for standard error: handle 2 when kosh gave one, else the
 * console. Standard output is flushed first, so the lines keep their
 * order on a screen that shows both. */
static void write_error_text(struct command *c, const char *text, size_t n)
{
    command_flush(c);
    char raw[2048], safe[SAFE_NAME_SIZE(sizeof raw)];     /* a longer line is cut */
    if (n >= sizeof raw)
        n = sizeof raw - 1;
    memcpy(raw, text, n);
    raw[n] = '\0';
    n = safe_line(raw, safe, sizeof safe);
    if (file_write(2, safe, n) < 0)
        console_write(safe, n);
}

static uint32_t console_flags(void)
{
    struct console_info info;
    return syscall1(SYS_CONSOLE_INFO, &info) == 0 ? info.flags : 0;
}

bool command_input_redirected(void)
{
    return console_flags() & CONSOLE_INFO_INPUT_REDIRECTED;
}

bool command_output_redirected(void)
{
    return console_flags() & CONSOLE_INFO_OUTPUT_REDIRECTED;
}

void command_wipe(void *p, size_t size)
{
    /* Through a volatile pointer: the compiler can't drop the stores as
     * "dead" before the memory is freed or goes out of scope. */
    volatile unsigned char *b = p;
    for (size_t i = 0; i < size; i++)
        b[i] = 0;
}

static void password_read_error(struct command *c, int err)
{
    if (err == -ENOTTY)
        command_error(c, err, "a password is typed at the keyboard; it can't come from a pipe "
                              "or a file");
    else if (err == -ECANCELED)
        command_error(c, err, "no password given; nothing was changed");
    else if (err == -E2BIG)
        command_error(c, err, "that password is too long");
    else
        command_error(c, err, "can't read the password");
}

int command_read_new_password(struct command *c, char *out, size_t size)
{
    char again[160];
    int err = command_read_password("New password: ", out, size);
    if (err == 0 && out[0] == '\0') {
        command_error(c, -EINVAL, "an empty password opens nothing; nothing was changed");
        return 1;
    }
    if (err == 0)
        err = command_read_password("The same again: ", again, sizeof again);
    if (err < 0) {
        password_read_error(c, err);
        command_wipe(out, size);
        command_wipe(again, sizeof again);
        return 1;
    }
    bool same = strcmp(out, again) == 0;
    command_wipe(again, sizeof again);
    if (!same) {
        command_wipe(out, size);
        command_error(c, -EINVAL, "the two passwords are not the same; nothing was changed");
        return 1;
    }
    return 0;
}

/* Give `pid` the keyboard while it runs, wait for it, and take the
 * keyboard back; its exit code (1 if the wait failed). */
static int wait_in_front(int64_t pid, int64_t handle)
{
    /* The kernel gives the keyboard back to us by itself when it ends;
     * asked again after, to be sure. */
    syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SET, (uint64_t)pid, 0);
    int code = 0;
    if (wait_child(pid, &code) < 0)
        code = 1;
    syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SET, (uint64_t)getpid(), 0);
    handle_close(handle);
    return code;
}

int command_run_as(struct command *c, const char *account, const char *const *argv,
                   size_t argc)
{
    /* May this program ask at all? (No password typed for nothing.) */
    int64_t may = process_spawn_as(NULL, NULL);
    if (may == -EACCES) {
        command_error(c, (int)may, "refused: an agent never runs anything as another account "
                                   "(docs/AGENTS.md)");
        return 1;
    }
    if (may == -EPERM) {
        command_error(c, (int)may, "refused: only a command typed in the window in front (or "
                                   "at the console) may ask for a password");
        return 1;
    }
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;

    struct process_spawn_as request;
    memset(&request, 0, sizeof request);
    if (account[0] == '\0' || strlen(account) >= sizeof request.account) {
        command_error(c, -EINVAL, "there is no account '%s'", account);
        return 1;
    }
    strlcpy(request.account, account, sizeof request.account);
    if (!root) {
        char prompt[64];
        snprintf(prompt, sizeof prompt, "Password for %s: ", account);
        int err = command_read_password(prompt, request.password, sizeof request.password);
        if (err == -ENOTTY)
            command_error(c, err, "a password is typed at the keyboard; it can't come from "
                                  "a pipe or a file");
        else if (err == -ECANCELED)
            command_error(c, err, "no password given; nothing was started");
        else if (err == -E2BIG)
            command_error(c, err, "that password is longer than any account's");
        else if (err < 0)
            command_error(c, err, "can't read the password");
        if (err < 0) {
            command_wipe(&request, sizeof request);
            return 1;
        }
    }
    request.spawn = (struct process_spawn){
        .program = (uint64_t)(uintptr_t)argv[0],
        .argv = (uint64_t)(uintptr_t)argv,
        .argc = argc,
        .cwd = 0,
        .std = { PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT },
        .flags = 0,
        .uid = PROCESS_SPAWN_SAME_ACCOUNT,
        .gid = PROCESS_SPAWN_SAME_ACCOUNT,
    };
    struct process_spawned spawned;
    int64_t pid = process_spawn_as(&request, &spawned);
    command_wipe(&request, sizeof request);
    if (pid < 0) {
        int err = (int)pid;
        if (err == -EACCES)
            command_error(c, err, "wrong password (or no account '%s')", account);
        else if (err == -EAGAIN)
            command_error(c, err, "too many wrong passwords for %s; wait a little and try "
                                  "again", account);
        else if (err == -ENOKEY)
            command_error(c, err, "the password is right, but %s can't be used yet: it still "
                                  "has the built-in password (change it with passwd), or its "
                                  "encrypted home has no key yet (log in as %s once)", account,
                          account);
        else if (err == -EUNTRUSTED)
            command_error(c, err, "'%s' is not in a place programs may run from", argv[0]);
        else if (err == -ENOEXEC)
            command_error(c, err, "%s may not run '%s' (or it is not a program)", account,
                          argv[0]);
        else if (err == -EPERM)
            command_error(c, err, "refused: %s is a service account; nothing runs as it "
                                  "from here", account);
        else if (err == -EHOSTDOWN || err == -ETIMEDOUT)
            command_error(c, err, "the account service isn't answering; try again");
        else if (err == -ENOENT)
            command_error(c, err, "there is no program '%s'", argv[0]);
        else
            command_error(c, err, "can't start %s as %s", argv[0], account);
        return 1;
    }
    return wait_in_front(pid, spawned.handle);
}

int command_run_foreground(const char *const *argv, size_t argc, int *exit_code)
{
    struct process_spawn request = {
        .program = (uint64_t)(uintptr_t)argv[0],
        .argv = (uint64_t)(uintptr_t)argv,
        .argc = argc,
        .cwd = 0,
        .std = { PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT },
        .flags = 0,
        .uid = PROCESS_SPAWN_SAME_ACCOUNT,
        .gid = PROCESS_SPAWN_SAME_ACCOUNT,
    };
    struct process_spawned spawned;
    int64_t pid = process_spawn(&request, &spawned);
    if (pid < 0)
        return (int)pid;
    *exit_code = wait_in_front(pid, spawned.handle);
    return 0;
}

/* One line typed at the keyboard, shown (echo) or not. */
static int read_typed_line(const char *prompt, char *out, size_t size, bool echo)
{
    if (size < 2)
        return -EINVAL;
    out[0] = '\0';
    if (command_input_redirected())
        return -ENOTTY;
    struct console_mode before;
    int err = console_mode(CONSOLE_MODE_GET, &before);
    if (err < 0)
        return err;
    struct console_mode hidden = {
        .flags = CONSOLE_LINE_MODE | CONSOLE_SIGNALS | (echo ? CONSOLE_ECHO : 0), .min = 1 };
    err = console_mode(CONSOLE_MODE_SET, &hidden);
    if (err < 0)
        return err;
    char cut[1024], safe[SAFE_NAME_SIZE(sizeof cut)];
    strlcpy(cut, prompt, sizeof cut);
    console_write(safe, safe_line(cut, safe, sizeof safe));
    /* Line mode hands over one whole line (or what fits; the rest comes
     * with the next reads, up to its '\n'). */
    size_t length = 0;
    bool too_long = false, ended = false;
    char chunk[64];
    while (!ended) {
        long n = console_read(chunk, sizeof chunk);
        if (n <= 0) {
            err = n == 0 || n == -EPIPE ? -ECANCELED : (int)n;
            break;
        }
        for (long i = 0; i < n && !ended; i++) {
            if (chunk[i] == '\n' || chunk[i] == '\r')
                ended = true;
            else if (length + 1 < size)
                out[length++] = chunk[i];
            else
                too_long = true;
        }
    }
    command_wipe(chunk, sizeof chunk);
    out[length] = '\0';
    struct console_mode back = { .flags = before.flags, .min = before.min,
                                 .time = before.time };
    console_mode(CONSOLE_MODE_SET, &back);
    if (!echo)
        console_write("\n", 1);        /* the Enter that wasn't shown */
    if (err == 0 && too_long)
        err = -E2BIG;
    if (err < 0)
        command_wipe(out, size);
    return err;
}

int command_read_password(const char *prompt, char *out, size_t size)
{
    return read_typed_line(prompt, out, size, false);
}

bool command_confirm(struct command *c, const char *prompt, const char *word)
{
    char typed[64];
    int err = read_typed_line(prompt, typed, sizeof typed, true);
    bool same = err == 0 && strcmp(typed, word) == 0;
    if (err == -ENOTTY)
        command_error(c, err, "this is confirmed at the keyboard; it can't come from a pipe "
                              "or a file. Nothing was changed");
    else if (!same)
        command_error(c, err < 0 && err != -E2BIG ? err : -ECANCELED,
                      "cancelled; nothing was changed");
    return same;
}

/* -------------------------------------------------------------- JSON -- */

static void json_raw(struct command *c, const char *text)
{
    command_write(c, text, strlen(text));
}

/* Text from outside (file names, account names) as a JSON string: what
 * isn't valid UTF-8 becomes \ufffd, so the output stays valid JSON
 * (json_text.c; tested on the host in lib_test.c). */
static void json_quoted(struct command *c, const char *text)
{
    command_write(c, "\"", 1);
    const unsigned char *p = (const unsigned char *)text;
    size_t left = strlen(text);
    while (left > 0) {
        char piece[JSON_TEXT_PIECE_MAX];
        size_t used;
        size_t n = json_text_piece(p, left, piece, &used);
        command_write(c, piece, n);
        p += used;
        left -= used;
    }
    command_write(c, "\"", 1);
}

/* A comma when needed, then "key": inside an object. */
static void json_key(struct command *c, const char *key)
{
    assert(c->depth > 0 && c->depth <= COMMAND_JSON_DEPTH);
    if (c->comma[c->depth - 1])
        command_write(c, ",", 1);
    c->comma[c->depth - 1] = true;
    if (key != NULL) {
        json_quoted(c, key);
        command_write(c, ":", 1);
    }
}

void json_string(struct command *c, const char *key, const char *value)
{
    json_key(c, key);
    json_quoted(c, value);
}

void json_int(struct command *c, const char *key, int64_t value)
{
    char text[24];
    json_key(c, key);
    snprintf(text, sizeof text, "%ld", (long)value);
    json_raw(c, text);
}

void json_uint(struct command *c, const char *key, uint64_t value)
{
    char text[24];
    json_key(c, key);
    snprintf(text, sizeof text, "%lu", (unsigned long)value);
    json_raw(c, text);
}

void json_bool(struct command *c, const char *key, bool value)
{
    json_key(c, key);
    json_raw(c, value ? "true" : "false");
}

void json_null(struct command *c, const char *key)
{
    json_key(c, key);
    json_raw(c, "null");
}

static void json_open(struct command *c, const char *key, const char *bracket)
{
    if (c->depth > 0)
        json_key(c, key);
    /* Deeper than the commands need is a bug in a command, not input. */
    assert(c->depth < COMMAND_JSON_DEPTH);
    json_raw(c, bracket);
    c->closer[c->depth] = bracket[0] == '[' ? ']' : '}';
    c->comma[c->depth++] = false;
}

void json_object(struct command *c, const char *key)  { json_open(c, key, "{"); }
void json_array(struct command *c, const char *key)   { json_open(c, key, "["); }

void json_end_object(struct command *c)
{
    assert(c->depth > 0);
    c->depth--;
    json_raw(c, "}");
}

void json_end_array(struct command *c)
{
    assert(c->depth > 0);
    c->depth--;
    json_raw(c, "]");
}

/* ----------------------------------------------------------- options -- */

static void show_help(struct command *c)
{
    command_print(c, "Usage: ");
    command_print_text(c, c->usage);          /* its own layout (L1) */
    command_print(c, "\n");
    if (c->about != NULL) {
        command_print(c, "\n");
        command_print_text(c, c->about);
        command_print(c, "\n");
    }
    command_print(c, "\n  --help       this text\n");
    if (c->options & COMMAND_JSON)
        command_print(c, "  --json       the result as JSON (version 1), for programs\n");
    if (c->options & COMMAND_PREVIEW)
        command_print(c, "  --preview    say what would be done, and do nothing\n");
    command_print(c, "  --selftest   check this command\n");
    /* The group kosh's `help` lists it in (K1786); its self-test checks
     * this line against the build's index for every command. */
    const char *group = help_group_name(c->group);
    if (group != NULL)          /* a program outside user/commands has none */
        command_print(c, "\nGroup: %s ('help %s' lists the others)\n", group, group);
}

int command_begin(struct command *c, int *argc, char **argv)
{
    c->json = c->preview = c->selftest = false;
    c->status = 0;
    c->used = 0;
    c->out_failed = false;
    c->out_error = 0;
    c->depth = 0;
    c->error_count = 0;
    c->errors = NULL;
    if (getcwd(c->cwd, sizeof c->cwd) < 0)
        strlcpy(c->cwd, "/", sizeof c->cwd);

    int kept = 1;
    bool options_over = false;
    for (int i = 1; i < *argc; i++) {
        const char *a = argv[i];
        if (!options_over && strcmp(a, "--") == 0)
            options_over = true;        /* kept: the command sees it too */
        else if (!options_over && strcmp(a, "--help") == 0) {
            show_help(c);
            command_flush(c);
            return 0;
        } else if (!options_over && strcmp(a, "--json") == 0) {
            if (!(c->options & COMMAND_JSON))
                return command_usage(c, "%s doesn't give JSON", c->name);
            c->json = true;
            continue;
        } else if (!options_over && strcmp(a, "--preview") == 0) {
            if (!(c->options & COMMAND_PREVIEW))
                return command_usage(c, "%s changes nothing, so it has no --preview", c->name);
            c->preview = true;
            continue;
        } else if (!options_over && strcmp(a, "--selftest") == 0) {
            c->selftest = true;
            continue;
        }
        argv[kept++] = argv[i];
    }
    *argc = kept;
    argv[kept] = NULL;
    if (c->json) {
        c->errors = calloc(COMMAND_ERRORS_KEPT, sizeof *c->errors);
        if (c->errors == NULL) {
            write_error_text(c, "out of memory\n", 14);
            return 1;
        }
        json_object(c, NULL);
        json_string(c, "command", c->name);
        json_int(c, "version", 1);
    }
    return COMMAND_RUN;
}

int command_end(struct command *c)
{
    if (c->json) {
        /* A command that stops inside an array or object (after a
         * failure) still gives whole JSON. */
        while (c->depth > 1) {
            c->depth--;
            json_raw(c, c->closer[c->depth] == ']' ? "]" : "}");
        }
        json_array(c, "errors");
        unsigned kept = c->error_count < COMMAND_ERRORS_KEPT ? c->error_count
                                                             : COMMAND_ERRORS_KEPT;
        for (unsigned i = 0; i < kept; i++) {
            const struct command_error *e = &c->errors[i];
            json_object(c, NULL);
            if (e->path[0] != '\0')
                json_string(c, "path", e->path);
            if (e->err != 0) {
                json_int(c, "errno", e->err < 0 ? -e->err : e->err);
                json_string(c, "error", error_name(e->err));
            }
            json_string(c, "message", e->message);
            json_end_object(c);
        }
        json_end_array(c);
        if (c->error_count > kept)
            json_uint(c, "errors_not_shown", c->error_count - kept);
        json_bool(c, "ok", c->status == 0);
        json_end_object(c);
        json_raw(c, "\n");
        free(c->errors);
        c->errors = NULL;
    }
    command_flush(c);
    if (c->out_error != 0) {
        /* The output is cut: never a success (M1). Said on standard error
         * (standard output is what failed). */
        char line[160];
        size_t n = snprintf(line, sizeof line, "%s: can't write standard output: %s (the "
                            "output is cut)\n", c->name, error_name(c->out_error));
        if (n >= sizeof line)
            n = sizeof line - 1;
        (void)file_write(2, line, n);   /* failing too: the exit code still tells */
        c->status = 1;
    }
    return c->status;
}

int command_usage(struct command *c, const char *format, ...)
{
    char text[SAFE_NAME_SIZE(512)];
    va_list args;
    va_start(args, format);
    size_t n = safe_vformat(text, sizeof text, format, args);  /* names escaped (L1) */
    va_end(args);
    char line[SAFE_NAME_SIZE(512) + 1024];
    size_t m = snprintf(line, sizeof line, "%s: %.*s\nUsage: %s\n", c->name, (int)n, text,
                        c->usage);
    if (m >= sizeof line)
        m = sizeof line - 1;
    write_error_text(c, line, m);
    return COMMAND_USAGE_EXIT;
}

bool command_flags(const char *arg, const char *letters, unsigned *set)
{
    if (arg[0] != '-' || arg[1] == '\0' || arg[1] == '-')
        return false;
    unsigned found = 0;
    for (const char *p = arg + 1; *p; p++) {
        const char *at = strchr(letters, *p);
        if (at == NULL)
            return false;
        found |= 1u << (at - letters);
    }
    *set |= found;
    return true;
}

/* ------------------------------------------------------------- words -- */

void command_size_text(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    int unit = 0;
    uint64_t whole = bytes, tenths = 0;
    while (whole >= 1024 && unit < 4) {
        tenths = (whole % 1024) * 10 / 1024;
        whole /= 1024;
        unit++;
    }
    if (unit == 0 || whole >= 100)
        snprintf(out, size, "%lu %s", (unsigned long)whole, units[unit]);
    else
        snprintf(out, size, "%lu.%lu %s", (unsigned long)whole, (unsigned long)tenths,
                 units[unit]);
}

void command_duration_text(uint64_t ms, char *out, size_t size)
{
    uint64_t s = ms / 1000;
    if (s >= 86400)
        snprintf(out, size, "%lud %luh %02lum %02lus", (unsigned long)(s / 86400),
                 (unsigned long)(s / 3600 % 24), (unsigned long)(s / 60 % 60),
                 (unsigned long)(s % 60));
    else
        snprintf(out, size, "%luh %02lum %02lus", (unsigned long)(s / 3600),
                 (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
}

void command_mode_text(uint32_t type, uint32_t mode, char out[11])
{
    static const char letters[] = "rwxrwxrwx";
    out[0] = type == FILE_TYPE_DIR ? 'd' : type == FILE_TYPE_LINK ? 'l' :
             type == FILE_TYPE_DEVICE ? 'c' : '-';
    for (int i = 0; i < 9; i++)
        out[1 + i] = (mode & (0400u >> i)) ? letters[i] : '-';
    if (mode & FILE_MODE_STICKY)
        out[9] = (mode & FILE_MODE_OTHER_X) ? 't' : 'T';
    out[10] = '\0';
}

void command_date_text(int64_t seconds, char out[20])
{
    if (seconds == 0) {
        strlcpy(out, "                ", 20);
        return;
    }
    struct date_time dt;
    time_from_unix(seconds, &dt);           /* the clock keeps local time */
    snprintf(out, 20, "%04d-%02u-%02u %02u:%02u", (int)dt.year, dt.month, dt.day, dt.hour,
             dt.minute);
}

/* The accounts, read once per program (ACCOUNT_LIST: anyone may). */
static struct account_entry accounts[ACCOUNT_LIST_MAX];
static long account_count = -1;

static void load_accounts(void)
{
    if (account_count < 0) {
        account_count = account_list(accounts, ACCOUNT_LIST_MAX);
        if (account_count < 0)
            account_count = 0;          /* names then show as numbers */
    }
}

const char *command_user_name(uint32_t uid, char *out, size_t size)
{
    load_accounts();
    for (long i = 0; i < account_count; i++)
        if (accounts[i].uid == uid) {
            strlcpy(out, accounts[i].name, size);
            return out;
        }
    snprintf(out, size, "uid %u", uid);
    return out;
}

const char *command_group_name(uint32_t gid, char *out, size_t size)
{
    load_accounts();
    for (long i = 0; i < account_count; i++)
        if (accounts[i].gid == gid) {
            strlcpy(out, accounts[i].group, size);
            return out;
        }
    snprintf(out, size, "gid %u", gid);
    return out;
}

int command_user_id(const char *name, uint32_t *uid, uint32_t *gid)
{
    int64_t number;
    load_accounts();
    for (long i = 0; i < account_count; i++)
        if (strcmp(accounts[i].name, name) == 0) {
            *uid = accounts[i].uid;
            if (gid != NULL)
                *gid = accounts[i].gid;
            return 0;
        }
    if (parse_int(name, &number) && number >= 0 && number <= UINT32_MAX) {
        *uid = (uint32_t)number;
        if (gid != NULL)
            *gid = (uint32_t)number;
        return 0;
    }
    return -ENOENT;
}

int command_group_id(const char *name, uint32_t *gid)
{
    int64_t number;
    load_accounts();
    for (long i = 0; i < account_count; i++)
        if (strcmp(accounts[i].group, name) == 0) {
            *gid = accounts[i].gid;
            return 0;
        }
    if (parse_int(name, &number) && number >= 0 && number <= UINT32_MAX) {
        *gid = (uint32_t)number;
        return 0;
    }
    return -ENOENT;
}

int command_mode_parse(const char *spec, uint32_t current, uint32_t *out)
{
    if (spec == NULL || *spec == '\0')
        return -EINVAL;
    /* Octal: 1 to 4 digits 0-7. */
    if (*spec >= '0' && *spec <= '7') {
        uint32_t mode = 0;
        size_t digits = 0;
        for (const char *p = spec; *p; p++, digits++) {
            if (*p < '0' || *p > '7' || digits == 4)
                return -EINVAL;
            mode = mode * 8 + (uint32_t)(*p - '0');
        }
        if (mode & ~(uint32_t)FILE_MODE_BITS)
            return -EINVAL;
        *out = mode;
        return 0;
    }
    /* Symbolic: clauses separated by ','. */
    uint32_t mode = current & FILE_MODE_BITS;
    const char *p = spec;
    for (;;) {
        uint32_t who = 0;                       /* bits of the classes named */
        for (; *p == 'u' || *p == 'g' || *p == 'o' || *p == 'a'; p++)
            who |= *p == 'u' ? 0700u : *p == 'g' ? 0070u : *p == 'o' ? 0007u : 0777u;
        if (who == 0)
            who = 0777u;                        /* "+x" means "a+x" */
        bool any_op = false;
        while (*p == '+' || *p == '-' || *p == '=') {
            any_op = true;
            char op = *p++;
            uint32_t bits = 0;
            for (; *p == 'r' || *p == 'w' || *p == 'x' || *p == 't'; p++) {
                if (*p == 't')
                    bits |= FILE_MODE_STICKY;
                else
                    bits |= who & (*p == 'r' ? 0444u : *p == 'w' ? 0222u : 0111u);
            }
            if (op == '+')
                mode |= bits;
            else if (op == '-')
                mode &= ~bits;
            else    /* '=': exactly these rwx for the classes named; the
                     * sticky bit stays unless 't' sets it (as on Linux) */
                mode = (mode & ~who) | bits;
        }
        if (!any_op)
            return -EINVAL;                     /* "u", "ug" or garbage */
        if (*p == '\0')
            break;
        if (*p++ != ',' || *p == '\0')
            return -EINVAL;
    }
    *out = mode;
    return 0;
}

int command_find_process(struct command *c, const char *word, struct process_entry *out)
{
    int64_t pid = 0;
    bool by_pid = parse_int(word, &pid);
    if (by_pid && pid <= 0) {
        command_error(c, -EINVAL, "%s is not a process id", word);
        return -EINVAL;
    }
    struct process_entry *list = malloc(PROCESS_LIST_MAX * sizeof *list);
    if (list == NULL) {
        command_error(c, -ENOMEM, "out of memory");
        return -ENOMEM;
    }
    long n = process_list(list, PROCESS_LIST_MAX);
    int err = -ESRCH;
    for (long i = 0; i < n && err < 0; i++) {
        bool match = by_pid ? list[i].pid == pid
                            : strcmp(list[i].name, word) == 0 &&
                              list[i].state == PROCESS_ENTRY_RUNNING;
        if (match) {
            *out = list[i];
            err = 0;
        }
    }
    free(list);
    if (err == 0 && out->state != PROCESS_ENTRY_RUNNING) {
        command_error(c, -ESRCH, "process %ld (%s) has already finished", (long)out->pid,
                      out->name);
        return -ESRCH;
    }
    if (err < 0 && by_pid)
        command_error(c, err, "there is no process %ld ('ps' lists them)", (long)pid);
    else if (err < 0)
        command_error(c, err, "no running program called %s ('ps' lists them)", word);
    return err;
}

void command_process_refused(struct command *c, const struct process_entry *p, int err)
{
    struct account_entry me;
    char owner[ACCOUNT_NAME_MAX + 8];
    bool known = identity(&me) == 0;
    if (err == -ESRCH)
        command_error(c, err, "process %ld (%s) has already finished", (long)p->pid, p->name);
    else if (err != -EPERM)
        command_error(c, err, "process %ld (%s): %s", (long)p->pid, p->name, error_name(err));
    else if (p->flags & PROCESS_ENTRY_INIT)
        command_error(c, err, "process %ld is process 1, the service manager; it can't be "
                      "touched", (long)p->pid);
    else if (known && me.uid != 0 && me.uid != p->uid)
        command_error(c, err, "process %ld (%s) belongs to %s; only they or root may "
                      "(try 'sudo %s ...')", (long)p->pid, p->name,
                      command_user_name(p->uid, owner, sizeof owner), c->name);
    else if (p->flags & PROCESS_ENTRY_SERVICE)
        command_error(c, err, "process %ld (%s) is a system service: 'service stop %s' "
                      "stops it (the security service: nobody may)", (long)p->pid, p->name,
                      p->name);
    else
        command_error(c, err, "process %ld (%s): not allowed - a program that isn't yours "
                      "is acted on only from the foreground (the console, or the window "
                      "the person is using), or the system refused it ('log' says which "
                      "rule)", (long)p->pid, p->name);
}

/* ------------------------------------------------------------- paths -- */

int command_path(struct command *c, const char *typed, char *out)
{
    int err = path_resolve(c->cwd, typed, out);
    if (err < 0)
        command_error(c, err, "%s: %s", typed,
                      err == -ENAMETOOLONG ? "the path is too long" : error_name(err));
    return err;
}

/* Does the volume `path` is on keep a mode per file? (Can't tell: yes.) */
static bool command_keeps_modes(const char *path)
{
    struct fs_info fs;
    if (fs_info(path, &fs) < 0)
        return true;
    char type[sizeof fs.type + 1];
    snprintf(type, sizeof type, "%.*s", (int)sizeof fs.type, fs.type);
    return strncmp(type, "fat", 3) != 0 && strcmp(type, "exfat") != 0 &&
           strcmp(type, "ntfs") != 0;
}

int command_copy_file_staged(const char *from, const char *to, struct file_save *staged,
                             uint64_t *copied, bool *reading)
{
    enum { CHUNK = 64 * 1024 };
    *copied = 0;
    *reading = true;
    int in = file_open(from, FILE_READ);
    if (in < 0)
        return in;
    *reading = false;
    struct file_info source;
    int err = file_fstat(in, &source);
    if (err < 0) {
        *reading = true;
        handle_close(in);
        return err;
    }
    struct file_save save;
    err = file_save_begin(&save, to);
    if (err < 0) {
        handle_close(in);
        return err;
    }
    /* A NEW file gets the source's permission bits, not file_save's 0644
     * for a file that wasn't there (audit 16, r4 M2: cp or mv of a 0600
     * file to another volume made it readable by every account). The
     * temporary is private (0600) until the save sets this, after the
     * data. A file that was there keeps its own mode, as file_save does.
     * (Mode 0 means "keep the temporary's" to file_save: a 0000 source
     * gives a 0600 copy, still the owner's alone.) From a volume that
     * keeps no modes (FAT, exFAT, NTFS: every file there says 0755 or
     * 0444, from where it is) the copy keeps file_save's ordinary 0644. */
    if (!save.replacing && command_keeps_modes(from))
        save.mode = source.mode & 0777u;
    char *buffer = malloc(CHUNK);
    if (buffer == NULL)
        err = -ENOMEM;
    while (err == 0) {
        long n = file_read(in, buffer, CHUNK);
        if (n <= 0) {
            err = (int)n;
            *reading = n < 0;
            break;
        }
        err = file_save_write(&save, buffer, (size_t)n);
        if (err == 0)
            *copied += (uint64_t)n;
    }
    free(buffer);
    handle_close(in);
    if (err < 0) {
        file_save_abort(&save);
        return err;
    }
    err = file_save_seal(&save);        /* an error: the new file is gone */
    if (err == 0)
        *staged = save;
    return err;
}

int command_copy_file(const char *from, const char *to, uint64_t *copied, bool *reading)
{
    struct file_save save;
    int err = command_copy_file_staged(from, to, &save, copied, reading);
    if (err < 0)
        return err;
    err = file_save_put_in_place(&save);
    if (err < 0)
        file_save_abort(&save);         /* `to` as it was, the copy gone */
    return err;
}

int command_destination(struct command *c, const char *from, const char *typed_to,
                        char *out)
{
    if (command_path(c, typed_to, out) < 0)
        return -EINVAL;
    struct file_info info;
    if (file_stat(out, &info) == 0 && info.type == FILE_TYPE_DIR) {
        char folder[FILE_PATH_MAX];
        strlcpy(folder, out, sizeof folder);
        int err = path_join(folder, path_name(from), out);
        if (err < 0) {
            command_error(c, err, "%s/%s: the path is too long", folder, path_name(from));
            return err;
        }
    }
    return 0;
}

/* --------------------------------------------------------- the reason -- */

/* The volume `path` is on: the longest mount point containing it, from
 * the volume list (anyone may read it). False if none is known. */
static bool volume_of(const char *path, char *out)
{
    static struct volume_device list[32];
    long n = volume_list(list, 32);
    size_t best = 0;
    bool found = false;
    for (long i = 0; i < n; i++) {
        size_t length = strlen(list[i].path);
        if (length > best && path_is_within(path, list[i].path)) {
            best = length;
            strlcpy(out, list[i].path, FILE_PATH_MAX);
            found = true;
        }
    }
    return found;
}

/* Why the volume `path` is on can't be written. */
static void read_only_why(const char *path, char *out, size_t size)
{
    struct fs_info info;
    if (fs_info(path, &info) < 0) {
        strlcpy(out, "it is mounted read-only", size);
        return;
    }
    if (info.device[0] != '\0') {
        /* The disk's own reason (the boot's write gates: drivers/usb/
         * msc.c, drivers/nvme.c, drivers/ahci.c) - only boot options
         * chosen at the keyboard open them. "usb0p1" is on "usb0". */
        static struct disk_info disks[16];
        long n = disk_list(disks, 16);
        for (long i = 0; i < n; i++) {
            size_t length = strlen(disks[i].name);
            if (strncmp(info.device, disks[i].name, length) != 0 ||
                !(disks[i].flags & DISK_READ_ONLY))
                continue;
            const char *reason = disks[i].read_only_reason;
            if (strstr(reason, "usbdisk=rw") != NULL)
                strlcpy(out, "USB disks are read-only in this boot; to write to them, start "
                             "Kovalen with a boot menu entry that writes to USB disks", size);
            else if (strstr(reason, "nvme=rw") != NULL)
                strlcpy(out, "the NVMe SSD is read-only: Kovalen leaves the computer's own "
                             "disk (Windows') as it is", size);
            else if (strstr(reason, "sata=rw") != NULL)
                strlcpy(out, "SATA disks are read-only in this boot (they may hold another "
                             "system); the boot option sata=rw writes to them", size);
            else if (reason[0] != '\0')
                snprintf(out, size, "the disk is read-only (%s)", reason);
            else
                strlcpy(out, "the disk is read-only (write-protected?)", size);
            return;
        }
    }
    if (strcmp(info.type, "ntfs") == 0)
        strlcpy(out, "Kovalen reads NTFS volumes but doesn't write them", size);
    else if (strcmp(info.type, "ext4") == 0)
        strlcpy(out, "this ext4 volume was mounted read-only ('log problems' says why)", size);
    else if (strcmp(info.type, "bootfs") == 0)
        strlcpy(out, "it holds the files Kovalen started with, which never change", size);
    else if (strcmp(info.type, "exfat") == 0)
        strlcpy(out, "this exFAT volume uses something Kovalen doesn't write, or wasn't "
                     "unmounted cleanly ('log problems' says which)", size);
    else if (strncmp(info.type, "fat", 3) == 0)
        strlcpy(out, "the disk refused writes when it was mounted ('log problems' says more)",
                size);
    else
        strlcpy(out, "it is mounted read-only", size);
}

/* The missing (or wrong) part of `path`, walking down from /. */
static bool missing_part(const char *path, char *out, size_t size, bool *whole)
{
    char part[FILE_PATH_MAX];
    size_t length = strlen(path);
    for (size_t i = 1; i <= length; i++) {
        if (path[i] != '/' && path[i] != '\0')
            continue;
        memcpy(part, path, i);
        part[i] = '\0';
        bool last = path[i] == '\0';
        struct file_info info;
        int err = file_stat(part, &info);
        if (err == -ENOENT) {
            *whole = last;
            if (file_lstat(part, &info) == 0 && info.type == FILE_TYPE_LINK)
                snprintf(out, size, "%s is a link to nothing", part);
            else
                snprintf(out, size, "there is no %s", part);
            return true;
        }
        if (err == 0 && !last && info.type != FILE_TYPE_DIR) {
            *whole = false;
            snprintf(out, size, "%s is a file, not a folder", part);
            return true;
        }
        if (err < 0)
            return false;               /* can't look further: say no more */
    }
    return false;
}

/* May the caller enter folder `info` (the x bit that applies to it)? */
static bool may_enter(const struct account_entry *me, const struct file_info *info)
{
    if (me->uid == 0)
        return true;
    if (info->uid == me->uid)
        return info->mode & FILE_MODE_OWNER_X;
    if (info->gid == me->gid)
        return info->mode & FILE_MODE_GROUP_X;
    return info->mode & FILE_MODE_OTHER_X;
}

/* Permission denied: whose the place in the way is. */
static void denied_why(const char *path, char *out, size_t size)
{
    struct account_entry me;
    char part[FILE_PATH_MAX], user[ACCOUNT_NAME_MAX + 8], mode[11];
    struct file_info info;
    bool known = identity(&me) == 0;
    size_t length = strlen(path);
    for (size_t i = 1; known && i < length; i++) {
        if (path[i] != '/')
            continue;
        memcpy(part, path, i);
        part[i] = '\0';
        if (file_stat(part, &info) == 0 && info.type == FILE_TYPE_DIR &&
            !may_enter(&me, &info)) {
            command_mode_text(info.type, info.mode, mode);
            snprintf(out, size, "permission denied: the folder %s is %s's (%s)", part,
                     command_user_name(info.uid, user, sizeof user), mode);
            return;
        }
    }
    const char *what = path;
    if (file_stat(path, &info) < 0) {
        path_parent(path, part);
        what = part;
        if (file_stat(part, &info) < 0) {
            strlcpy(out, "permission denied", size);
            return;
        }
    }
    command_mode_text(info.type, info.mode, mode);
    snprintf(out, size, "permission denied: %s%s is %s's (%s)",
             info.type == FILE_TYPE_DIR ? "the folder " : "", what,
             command_user_name(info.uid, user, sizeof user), mode);
}

static void explain(const char *path, int err, char *out, size_t size, bool it, bool *whole)
{
    const char *name = it ? "it" : path;
    char volume[FILE_PATH_MAX];
    *whole = false;
    switch (err) {
    case -ENOENT:
    case -ENOTDIR:
        if (missing_part(path, out, size, whole))
            return;
        if (err == -ENOTDIR)
            snprintf(out, size, "%s is not a folder", name);
        else
            strlcpy(out, "not found", size);
        return;
    case -EROFS: {
        char why[200];
        read_only_why(path, why, sizeof why);
        if (volume_of(path, volume))
            snprintf(out, size, "%s is read-only: %s", volume, why);
        else
            snprintf(out, size, "read-only: %s", why);
        return;
    }
    case -EACCES:
        denied_why(path, out, size);
        return;
    case -ENOSPC: {
        struct fs_info info;
        char free_text[24];
        if (volume_of(path, volume) && fs_info(volume, &info) == 0) {
            command_size_text(info.free_bytes, free_text, sizeof free_text);
            snprintf(out, size, "no room left on %s (%s free)", volume, free_text);
        } else {
            strlcpy(out, "no room left on the disk", size);
        }
        return;
    }
    case -EEXIST:
        *whole = true;
        snprintf(out, size, "%s already exists", path);
        return;
    case -EISDIR:
        snprintf(out, size, "%s is a folder", name);
        return;
    case -ENOTEMPTY:
        snprintf(out, size, "%s is not empty", name);
        return;
    case -EBUSY:
        snprintf(out, size, "%s is in use (a program has it open, or a volume is mounted "
                 "there)", name);
        return;
    case -ETXTBSY:
        snprintf(out, size, "%s is a program that is running", name);
        return;
    case -ENAMETOOLONG:
        strlcpy(out, "the name or the path is too long", size);
        return;
    case -EIO:
        strlcpy(out, "the disk could not read or write it (an I/O error)", size);
        return;
    case -EXDEV:
        strlcpy(out, "that is on another volume", size);
        return;
    case -EPERM:
        /* An agent's refusal, or a rule of the system: the kernel names
         * it in the log (docs/AGENTS.md); say it plainly here. */
        strlcpy(out, "not allowed (a rule of the system refused it; 'log' says which)", size);
        return;
    default:
        strlcpy(out, error_name(err), size);
        return;
    }
}

void command_explain(const char *path, int err, char *out, size_t size)
{
    bool whole;
    explain(path, err, out, size, false, &whole);
}

static void keep_error(struct command *c, int err, const char *path, const char *message)
{
    c->status = 1;
    if (c->errors != NULL && c->error_count < COMMAND_ERRORS_KEPT) {
        struct command_error *e = &c->errors[c->error_count];
        e->err = err;
        strlcpy(e->path, path != NULL ? path : "", sizeof e->path);
        strlcpy(e->message, message, sizeof e->message);
    }
    c->error_count++;
}

void command_fail(struct command *c, const char *action, const char *path, int err)
{
    char why[FILE_PATH_MAX + 200];
    char line[2 * FILE_PATH_MAX + 300];
    bool whole;
    explain(path, err, why, sizeof why, true, &whole);
    size_t n;
    /* The path (a name) with its line controls escaped (L1). */
    if (whole)
        n = safe_format(line, sizeof line, "%s: %s", c->name, why);
    else
        n = safe_format(line, sizeof line, "%s: can't %s %s: %s", c->name, action, path, why);
    if (n > sizeof line - 40)
        n = sizeof line - 40;
    struct account_entry me;
    if (err == -EACCES && identity(&me) == 0 && me.uid != 0)
        n += snprintf(line + n, sizeof line - n, " (try 'sudo %s ...')", c->name);
    line[n++] = '\n';
    write_error_text(c, line, n);
    /* The JSON's message is the reason alone; the path is its own key. */
    if (whole)
        keep_error(c, err, path, why);
    else {
        char message[200];
        snprintf(message, sizeof message, "can't %s it: %s", action, why);
        keep_error(c, err, path, message);
    }
}

void command_error(struct command *c, int err, const char *format, ...)
{
    char text[600], safe[SAFE_NAME_SIZE(600)], line[SAFE_NAME_SIZE(600) + 100];
    va_list args;
    va_start(args, format);
    size_t n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (n >= sizeof text)
        n = sizeof text - 1;
    /* For the screen, its names' line controls escaped (L1); the JSON
     * gets the text as it is (json_string escapes it). */
    va_start(args, format);
    safe_vformat(safe, sizeof safe, format, args);
    va_end(args);
    size_t m = snprintf(line, sizeof line, "%s: %s\n", c->name, safe);
    if (m >= sizeof line)
        m = sizeof line - 1;
    write_error_text(c, line, m);
    keep_error(c, err, NULL, text);
}

/* ---------------------------------------------------------- selftest -- */

int command_run_capture(const char *const *argv, size_t argc, char *output, size_t size)
{
    int ends[2];
    int err = pipe_create(ends, 0);
    if (err < 0)
        return err;
    struct process_spawn request = {
        .program = (uint64_t)(uintptr_t)argv[0],
        .argv = (uint64_t)(uintptr_t)argv,
        .argc = argc,
        .cwd = 0,
        .std = { PIPE_SPAWN_INHERIT, ends[1], ends[1] },
        .flags = 0,
        .uid = PROCESS_SPAWN_SAME_ACCOUNT,
        .gid = PROCESS_SPAWN_SAME_ACCOUNT,
    };
    struct process_spawned spawned;
    int64_t pid = process_spawn(&request, &spawned);
    handle_close(ends[1]);              /* the child holds its own copy */
    if (pid < 0) {
        handle_close(ends[0]);
        return (int)pid;
    }
    /* Read until the child's end closes (it ended), keeping what fits. */
    size_t used = 0;
    char scratch[512];
    for (;;) {
        long n = used + 1 < size ? file_read(ends[0], output + used, size - 1 - used)
                                 : file_read(ends[0], scratch, sizeof scratch);
        if (n <= 0)
            break;
        if (used + 1 < size)
            used += (size_t)n;
    }
    if (size > 0)
        output[used] = '\0';
    handle_close(ends[0]);
    int code = 0;
    int64_t r = wait_child(pid, &code);
    handle_close(spawned.handle);
    return r < 0 ? (int)r : code;
}

int command_scratch(const char *name, char *out)
{
    snprintf(out, FILE_PATH_MAX, "/tmp/%s-test-%ld", name, (long)getpid());
    command_scratch_remove(out);            /* left by an earlier run */
    return dir_create(out);
}

void command_scratch_remove(const char *path)
{
    struct file_info info;
    if (file_lstat(path, &info) < 0)
        return;
    struct op_report report;
    report_init(&report);
    delete_tree(path, &report, NULL);
}

bool command_contains(const char *haystack, const char *needle)
{
    return strstr(haystack, needle) != NULL;
}

/* A strict reader for command_json_whole: each returns where the value it
 * read ends, or NULL (not JSON). `depth` bounds the nesting. */
static const char *json_skip_space(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

static const char *json_read_value(const char *p, int depth);

static const char *json_read_string(const char *p)
{
    if (*p++ != '"')
        return NULL;
    while (*p != '"') {
        unsigned char ch = (unsigned char)*p;
        if (ch < 0x20)
            return NULL;                /* a raw control character, or the end */
        if (ch == '\\') {
            p++;
            if (*p == 'u') {
                for (int i = 1; i <= 4; i++) {
                    char h = p[i];
                    if (!((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') ||
                          (h >= 'A' && h <= 'F')))
                        return NULL;
                }
                p += 4;
            } else if (*p == '\0' || strchr("\"\\/bfnrt", *p) == NULL) {
                return NULL;
            }
        }
        p++;
    }
    return p + 1;
}

static const char *json_read_number(const char *p)
{
    if (*p == '-')
        p++;
    if (*p == '0')
        p++;
    else if (*p >= '1' && *p <= '9')
        while (*p >= '0' && *p <= '9')
            p++;
    else
        return NULL;
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9'))
            return NULL;
        while (*p >= '0' && *p <= '9')
            p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-')
            p++;
        if (!(*p >= '0' && *p <= '9'))
            return NULL;
        while (*p >= '0' && *p <= '9')
            p++;
    }
    return p;
}

static const char *json_read_list(const char *p, int depth, char close, bool keys)
{
    p = json_skip_space(p + 1);
    if (*p == close)
        return p + 1;
    for (;;) {
        if (keys) {
            p = json_read_string(p);
            if (p == NULL)
                return NULL;
            p = json_skip_space(p);
            if (*p++ != ':')
                return NULL;
        }
        p = json_read_value(p, depth + 1);
        if (p == NULL)
            return NULL;
        p = json_skip_space(p);
        if (*p == close)
            return p + 1;
        if (*p++ != ',')
            return NULL;
        p = json_skip_space(p);
    }
}

static const char *json_read_value(const char *p, int depth)
{
    if (depth > 64)
        return NULL;
    p = json_skip_space(p);
    switch (*p) {
    case '{': return json_read_list(p, depth, '}', true);
    case '[': return json_read_list(p, depth, ']', false);
    case '"': return json_read_string(p);
    case 't': return strncmp(p, "true", 4) == 0 ? p + 4 : NULL;
    case 'f': return strncmp(p, "false", 5) == 0 ? p + 5 : NULL;
    case 'n': return strncmp(p, "null", 4) == 0 ? p + 4 : NULL;
    default:  return json_read_number(p);
    }
}

bool command_json_whole(const char *text)
{
    const char *end = json_read_value(text, 0);
    return end != NULL && *json_skip_space(end) == '\0';
}
