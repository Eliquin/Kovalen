/*
 * shortcut_text.c - a shortcut file's text: read as hostile input, and
 * written. No system calls here (shortcut_text.h says why). The format:
 *
 *     Kovalen shortcut 1
 *     target=/home/anna/Videos/holiday.mp4
 *
 * The first line, exactly, says what it is and its version. Then
 * "key=value" lines; `target` is the only key version 1 has, and keys it
 * doesn't know are passed over so a later version can add some. Lines
 * may end in LF or CR LF. Everything is checked: the size, no NUL, the
 * length of every line, exactly one target, and the target absolute and
 * canonical - a path with ".." or "//" is refused, never quietly made
 * into another one.
 */
#ifdef SHORTCUT_HOST                    /* the host test and the fuzzer */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "fileops/shortcut_text.h"

static const char MAGIC[] = "Kovalen shortcut 1";
static const char KEY_TARGET[] = "target=";

bool name_is_shortcut(const char *name)
{
    size_t n = strlen(name), e = sizeof SHORTCUT_EXTENSION - 1;
    if (n <= e)
        return false;                   /* ".kshortcut" alone has no name */
    const char *tail = name + n - e;
    for (size_t i = 0; i < e; i++) {
        char c = tail[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + 32);
        if (c != SHORTCUT_EXTENSION[i])
            return false;
    }
    return true;
}

void shortcut_display_name(const char *name, char *out, size_t size)
{
    if (size == 0)
        return;
    size_t n = strlen(name);
    if (name_is_shortcut(name))
        n -= sizeof SHORTCUT_EXTENSION - 1;
    if (n >= size)
        n = size - 1;
    memcpy(out, name, n);
    out[n] = '\0';
}

int shortcut_rename_name(const char *old_name, const char *typed, char *out, size_t size)
{
    bool add = name_is_shortcut(old_name) && typed[0] != '\0' && !name_is_shortcut(typed);
    int n = snprintf(out, size, "%s%s", typed, add ? SHORTCUT_EXTENSION : "");
    if (n < 0 || (size_t)n >= size)
        return -ENAMETOOLONG;
    return 0;
}

bool shortcut_target_ok(const char *path)
{
    size_t n = strnlen(path, SHORTCUT_TARGET_MAX);
    if (n == 0 || n >= SHORTCUT_TARGET_MAX || path[0] != '/')
        return false;
    if (n == 1)
        return true;                    /* "/" */
    if (path[n - 1] == '/')
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)path[i] < 0x20 || path[i] == 0x7F)
            return false;               /* no control characters, no newline */
    /* Each part between slashes: not empty, not "." nor "..". */
    const char *p = path + 1;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t len = slash != NULL ? (size_t)(slash - p) : strlen(p);
        if (len == 0 || (len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.'))
            return false;
        p += len + (slash != NULL ? 1 : 0);
        if (slash != NULL && *p == '\0')
            return false;               /* a '/' at the end (caught above too) */
    }
    return true;
}

static int parse(const char *data, size_t size, struct shortcut *out)
{
    if (size == 0 || size > SHORTCUT_MAX_BYTES || memchr(data, '\0', size) != NULL)
        return -EINVAL;
    size_t at = 0, line = 0;
    bool have_target = false;
    while (at < size) {
        const char *start = data + at;
        const char *end = memchr(start, '\n', size - at);
        size_t length = end != NULL ? (size_t)(end - start) : size - at;
        at += length + (end != NULL ? 1 : 0);
        if (length > 0 && start[length - 1] == '\r')
            length--;                   /* written on Windows: CR LF */
        if (length >= SHORTCUT_TARGET_MAX + sizeof KEY_TARGET)
            return -EINVAL;             /* no line of the format is this long */
        if (line++ == 0) {
            if (length != sizeof MAGIC - 1 || memcmp(start, MAGIC, length) != 0)
                return -EINVAL;         /* not a shortcut, or a version we can't read */
            continue;
        }
        if (length == 0)
            continue;
        size_t key = sizeof KEY_TARGET - 1;
        if (length > key && memcmp(start, KEY_TARGET, key) == 0) {
            if (have_target)
                return -EINVAL;         /* two targets: which one? */
            size_t n = length - key;
            if (n >= SHORTCUT_TARGET_MAX)
                return -EINVAL;
            memcpy(out->target, start + key, n);
            out->target[n] = '\0';
            if (!shortcut_target_ok(out->target))
                return -EINVAL;
            have_target = true;
        }
        /* Any other line: a later version's key, passed over. */
    }
    return have_target ? 0 : -EINVAL;
}

int shortcut_parse(const char *data, size_t size, struct shortcut *out)
{
    memset(out, 0, sizeof *out);
    int r = parse(data, size, out);
    if (r < 0)
        memset(out, 0, sizeof *out);   /* a refusal leaves nothing behind */
    return r;
}

int shortcut_format(const char *target, char *out, size_t size)
{
    if (!shortcut_target_ok(target))
        return -EINVAL;
    int n = snprintf(out, size, "%s\n%s%s\n", MAGIC, KEY_TARGET, target);
    if (n < 0 || (size_t)n >= size)
        return -ENAMETOOLONG;
    return n;
}
