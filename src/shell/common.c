/*
 * common.c - shared helpers for the shell commands. See common.h.
 */
#include "shell/common.h"
#include "shell/complete.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "input/tty.h"
#include "lib/line_edit.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "proc/terminal.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "drivers/screen.h"

/* The console's shell. Terminal windows' are made by shell_terminal_main
 * (shell.c). */
static struct shell_session console_session = { .cwd = "/" };

struct shell_session *shell_session(void)
{
    struct thread *self = thread_current();
    if (self != NULL && self->shell_session != NULL)
        return self->shell_session;
    return &console_session;
}

struct shell_session *shell_console_session(void)
{
    return &console_session;
}

bool shell_window_may_act(const char *command)
{
    struct terminal *terminal = shell_session()->terminal;
    if (terminal == NULL)
        return true;                    /* the console: someone is there */
    struct process *owner = process_find(terminal_owner(terminal));
    bool allowed = owner != NULL && process_in_foreground(owner);
    if (owner != NULL)
        process_put(owner);
    if (!allowed)
        kprintf("%s: not allowed from a window in the background\n", command);
    return allowed;
}

int shell_split(char *line, const char **words, int max)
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

const char *shell_cwd(void)
{
    return shell_session()->cwd;
}

int shell_set_cwd(const char *path)
{
    char typed[FILE_PATH_MAX], normal[FILE_PATH_MAX];
    int err = shell_path(path, typed);
    /* The folder's real path (links resolved): `pwd` shows where it is,
     * and a link changed later can't move the shell somewhere else. */
    if (err == 0)
        err = vfs_realpath(typed, true, normal);
    struct file_info info;
    if (err == 0)
        err = vfs_stat(normal, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR)
        err = -ENOTDIR;
    if (err == 0) {
        /* Going into a directory needs x on it (as `cd` on Unix). */
        struct cred me = cred_current();
        err = cred_check(&me, &info, ACCESS_EXEC);
    }
    if (err == 0)
        strlcpy(shell_session()->cwd, normal, sizeof shell_session()->cwd);
    return err;
}

int shell_path(const char *typed, char *out)
{
    return vfs_join(shell_session()->cwd, typed, out);
}

static void echo(const char *text, size_t length, void *context)
{
    (void)context;
    console_write(text, length);
}

static void prompt_again(void *context)
{
    (void)context;
    shell_prompt();
}

/* A command line gets Tab completion and the prompt helpers; an answer
 * ("login:", "Delete? (y/n)") only the editing and the history. */
static void read_line(char *line, size_t capacity, bool command)
{
    struct shell_session *session = shell_session();
    const struct line_edit_io io = {
        .write = echo, .context = NULL,
        .complete = command ? shell_complete : NULL,
        .completion = command ? &session->completion : NULL,
        .prompt = command ? prompt_again : NULL,
    };
    struct line_editor editor;
    line_edit_start(&editor, line, capacity, &session->history, &io);
    for (;;) {
        char c;
        if (session->terminal == NULL) {
            c = tty_getc();
        } else if (terminal_read(session->terminal, &c, 1, false) < 0) {
            session->ended = true;      /* the window is gone */
            line[0] = '\0';
            return;
        }
        enum line_edit_result result = line_edit_feed(&editor, c);
        if (result == LINE_EDIT_DONE)
            return;
        /* Ctrl+D on an empty line means nothing to the shell: keep going. */
    }
}

void shell_read_line(char *line, size_t capacity)
{
    read_line(line, capacity, false);
}

void shell_read_command(char *line, size_t capacity)
{
    read_line(line, capacity, true);
}

bool shell_read_secret(char *line, size_t capacity)
{
    struct shell_session *session = shell_session();
    size_t length = 0;
    bool ok = true;
    for (;;) {
        char c;
        if (session->terminal == NULL) {
            c = tty_getc();
        } else if (terminal_read(session->terminal, &c, 1, false) < 0) {
            session->ended = true;
            ok = false;
            break;
        }
        if (c == '\n' || c == '\r')
            break;
        if (c == '\b' || c == 0x7F) {
            if (length > 0)
                length--;
            continue;
        }
        if ((unsigned char)c < 0x20)
            continue;                   /* escape sequences, Tab, ... */
        if (length + 1 < capacity)
            line[length++] = c;
    }
    line[length] = '\0';
    kprintf("\n");
    return ok;
}

uint64_t shell_break_mark(void)
{
    struct terminal *t = shell_session()->terminal;
    return t != NULL ? terminal_interrupts(t) : tty_interrupt_count();
}

bool shell_break_pressed(uint64_t mark)
{
    struct terminal *t = shell_session()->terminal;
    /* A closed window counts as Ctrl+C: nobody is left to wait for. */
    if (t != NULL && terminal_hung_up(t))
        return true;
    return shell_break_mark() != mark;
}

void shell_color(enum shell_color color)
{
    if (shell_session()->terminal != NULL) {
        static const char *const codes[] = {
            [SHELL_GREEN] = "\x1b[92m", [SHELL_RED] = "\x1b[91m",
            [SHELL_WHITE] = "\x1b[97m", [SHELL_GRAY] = "\x1b[0m",
        };
        kprintf("%s", codes[color]);
        return;
    }
    static const uint32_t colors[] = {
        [SHELL_GREEN] = COLOR_GREEN, [SHELL_RED] = COLOR_RED,
        [SHELL_WHITE] = COLOR_WHITE, [SHELL_GRAY] = COLOR_GRAY,
    };
    screen_set_color(colors[color]);
}
