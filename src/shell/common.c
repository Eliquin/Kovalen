/*
 * common.c - shared helpers for the shell commands. See common.h.
 */
#include "shell/common.h"
#include "fs/vfs.h"
#include "drivers/keyboard.h"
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
    if (err == 0)
        strlcpy(cwd, normal, sizeof cwd);
    return err;
}

int shell_path(const char *typed, char *out)
{
    return vfs_join(cwd, typed, out);
}

void shell_read_line(char *line, size_t capacity)
{
    size_t length = 0;
    for (;;) {
        char c = keyboard_getc();
        if (c == '\n') {
            kprintf("\n");
            line[length] = '\0';
            return;
        }
        if (c == '\b') {
            if (length > 0) {               /* don't delete past the prompt */
                length--;
                kprintf("\b");
            }
            continue;
        }
        if ((unsigned char)c >= ' ' && length + 1 < capacity) {
            line[length++] = c;
            kprintf("%c", c);
        }
    }
}

uint64_t shell_break_mark(void)
{
    return keyboard_interrupt_count();
}

bool shell_break_pressed(uint64_t mark)
{
    return keyboard_interrupt_count() != mark;
}
