/*
 * clip.c - the system clipboard at the console (proc/clipboard.h).
 *
 *   clip                     what is on it: the text, or the files
 *   clip TEXT                put TEXT on it (paste it in Notepad)
 *   clip < FILE              put a text file's contents on it
 *   clip > FILE              write its text into a file (>> adds)
 *   clip clear               empty it
 *
 * The console and the desktop share the one clipboard: copy a line in
 * Notepad, leave the desktop, and `clip` shows it - or the other way
 * round.
 */
#include "shell/clip.h"
#include "shell/common.h"
#include "proc/clipboard.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define SHOWN_MAX  4096         /* bytes of text `clip` prints at most */

/* Format `format` of the clipboard, NUL-terminated, from kmalloc; NULL
 * if it isn't there (*error). */
static char *get_format(uint32_t format, size_t *length, int *error)
{
    for (int round = 0; round < 8; round++) {
        int64_t size = clipboard_get(format, NULL, 0, NULL, false);
        if (size < 0) {
            *error = (int)size;
            return NULL;
        }
        char *text = kmalloc((size_t)size + 1);
        if (text == NULL) {
            *error = -ENOMEM;
            return NULL;
        }
        int64_t got = clipboard_get(format, text, (size_t)size, NULL, false);
        if (got >= 0 && got <= size) {
            text[got] = '\0';
            *length = (size_t)got;
            return text;
        }
        kfree(text);                    /* it changed in between: again */
        if (got < 0) {
            *error = (int)got;
            return NULL;
        }
    }
    *error = -EAGAIN;
    return NULL;
}

static char *get_text(size_t *length, int *error)
{
    return get_format(CLIPBOARD_TEXT, length, error);
}

static void put(const char *text, size_t length)
{
    struct clipboard_part part = { CLIPBOARD_TEXT, text, length };
    struct cred me = cred_current();
    int64_t r = clipboard_set(&part, 1, 0, 0, me.uid, false);
    if (r == -EINVAL)
        kprintf("clip: that has NUL bytes - it isn't text\n");
    else if (r == -EFBIG)
        kprintf("clip: too big for the clipboard (at most %u MiB of text)\n",
                CLIPBOARD_ITEM_MAX >> 20);
    else if (r < 0)
        kprintf("clip: %s\n", error_name((int)r));
    else
        kprintf("On the clipboard: %lu byte(s) of text.\n", (uint64_t)length);
}

static void show(void)
{
    struct clipboard_info info;
    clipboard_info(&info);
    if (info.formats == 0) {
        kprintf("The clipboard is empty.\n");
        return;
    }
    if (info.formats & (1u << CLIPBOARD_FILES))
        kprintf("Files, to be %s (paste them in Files):\n",
                (info.flags & CLIPBOARD_CUT) ? "moved" : "copied");
    /* The text; a clip of files only (a program may store just those)
     * shows its paths. */
    size_t length;
    int err;
    char *text = get_text(&length, &err);
    if (text == NULL && err == -ENOENT)
        text = get_format(CLIPBOARD_FILES, &length, &err);
    if (text == NULL) {
        kprintf("clip: can't read it: %s\n", error_name(err));
        return;
    }
    bool cut = length > SHOWN_MAX;
    if (cut)
        text[SHOWN_MAX] = '\0';
    kprintf("%s%s", text, length > 0 && text[cut ? SHOWN_MAX - 1 : length - 1] == '\n' ? "" : "\n");
    if (cut)
        kprintf("... (%lu bytes in all; 'clip > file' saves everything)\n", (uint64_t)length);
    kfree(text);
}

/* clip < FILE */
static void from_file(const char *typed)
{
    char path[FILE_PATH_MAX];
    void *data;
    size_t size;
    int err = shell_path(typed, path);
    if (err == 0)
        err = vfs_read_whole(path, CLIPBOARD_ITEM_MAX, &data, &size);
    if (err < 0) {
        kprintf("clip: %s: %s\n", typed, err == -EFBIG ? "too big for the clipboard"
                                                       : error_name(err));
        return;
    }
    put(data, size);
    kfree(data);
}

/* clip > FILE, clip >> FILE */
static void to_file(const char *typed, bool append)
{
    size_t length;
    int err;
    char *text = get_text(&length, &err);
    if (text == NULL) {
        kprintf("clip: %s\n", err == -ENOENT ? "there is no text on the clipboard"
                                             : error_name(err));
        return;
    }
    char path[FILE_PATH_MAX];
    struct vfs_file *f = NULL;
    err = shell_path(typed, path);
    if (err == 0)
        err = vfs_open(path, FILE_WRITE | FILE_CREATE | (append ? FILE_APPEND : FILE_TRUNCATE),
                       &f);
    if (err == 0) {
        long n = vfs_write(f, text, length);
        err = n < 0 ? (int)n : (size_t)n == length ? 0 : -ENOSPC;
        vfs_close(f);
    }
    if (err < 0)
        kprintf("clip: %s: %s\n", typed, error_name(err));
    kfree(text);
}

/* The rest of the line after '<', '>' or '>>', without the blanks. */
static const char *operand(const char *p)
{
    while (*p == ' ')
        p++;
    return p;
}

void cmd_clip(const char *args)
{
    while (*args == ' ')
        args++;
    struct cred me = cred_current();
    if (!clipboard_may_use(me.uid)) {
        kprintf("clip: the clipboard is the logged-in person's; this account can't use it\n");
        return;
    }
    if (*args == '\0') {
        show();
    } else if (strcmp(args, "clear") == 0) {
        clipboard_clear(0);
        kprintf("The clipboard is empty now.\n");
    } else if (args[0] == '<' || args[0] == '>') {
        bool append = args[0] == '>' && args[1] == '>';
        const char *file = operand(args + (append ? 2 : 1));
        if (*file == '\0')
            kprintf("Usage: clip < file, clip > file, clip >> file\n");
        else if (args[0] == '<')
            from_file(file);
        else
            to_file(file, append);
    } else {
        put(args, strlen(args));
    }
}
