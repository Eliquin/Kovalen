/*
 * common.c - shared helpers for the shell commands. See common.h.
 */
#include "shell/common.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "input/tty.h"
#include "lib/line_edit.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

static char cwd[FILE_PATH_MAX] = "/";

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
    return cwd;
}

int shell_set_cwd(const char *path)
{
    char normal[FILE_PATH_MAX];
    int err = shell_path(path, normal);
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
        strlcpy(cwd, normal, sizeof cwd);
    return err;
}

int shell_path(const char *typed, char *out)
{
    return vfs_join(cwd, typed, out);
}

/* The shell's history: Up and Down bring back earlier commands. */
static struct line_history history;

static void echo(const char *text, size_t length, void *context)
{
    (void)context;
    console_write(text, length);
}

void shell_read_line(char *line, size_t capacity)
{
    static const struct line_edit_io io = { .write = echo, .context = NULL };
    struct line_editor editor;
    line_edit_start(&editor, line, capacity, &history, &io);
    for (;;) {
        enum line_edit_result result = line_edit_feed(&editor, tty_getc());
        if (result == LINE_EDIT_DONE)
            return;
        /* Ctrl+D on an empty line means nothing to the shell: keep going. */
    }
}

uint64_t shell_break_mark(void)
{
    return tty_interrupt_count();
}

bool shell_break_pressed(uint64_t mark)
{
    return tty_interrupt_count() != mark;
}
