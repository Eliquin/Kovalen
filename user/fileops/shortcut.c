/*
 * shortcut.c - shortcuts: small files that stand for another file or
 * folder, as Windows' .lnk files do (owner, 25 December 2026: shortcut
 * files rather than symbolic links, so they work on any volume, FAT and
 * exFAT USB sticks included). This file reads and makes them on disk;
 * the text itself - the format, strict parsing - is shortcut_text.c.
 *
 * "NAME.kshortcut": the NAME is the shortcut's own. It starts as the
 * target's name ("Projects", then "Projects (2)") and the person may
 * rename it. Files and the desktop show it without the extension, with a
 * small white tile and accent arrow over the target's icon (the owner's
 * look "A"; shortcut_badge.c).
 *
 * WHY IT IS SAFE TO OPEN ONE
 * A shortcut can come from anywhere - a USB stick, a download, an
 * archive - so it is read as hostile input (shortcut_text.c), at most
 * SHORTCUT_MAX_BYTES. It only ever OPENS its target the way opening the
 * target itself would: a folder is shown, a file is opened with its app,
 * a program is run - and running a program stays the person's alone, by
 * Files' and the desktop's own gates on the target. It can't carry
 * arguments, a working folder or a command line: nothing a .lnk file has
 * been misused for. A shortcut to a shortcut is never followed (no chains,
 * no loops): it opens as a file.
 *
 * WHAT IT DOESN'T DO
 * It names a path, not the file itself: a target moved or renamed is not
 * followed (Windows' link tracking isn't here; PLAN.md K800). Opening it
 * then says so and offers to delete the shortcut.
 */
#include "fileops/fileops.h"

int shortcut_read(const char *path, struct shortcut *out)
{
    memset(out, 0, sizeof *out);
    int fd = file_open(path, FILE_READ);
    if (fd < 0)
        return (int)fd;
    char data[SHORTCUT_MAX_BYTES + 1];
    size_t got = 0;
    int err = 0;
    for (;;) {
        long n = file_read(fd, data + got, sizeof data - got);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (n == 0)
            break;
        got += (size_t)n;
        if (got > SHORTCUT_MAX_BYTES) {
            err = -EFBIG;               /* far too big for a shortcut */
            break;
        }
    }
    handle_close(fd);
    if (err < 0)
        return err;
    return shortcut_parse(data, got, out);
}

int shortcut_create(const char *dir, const char *target, char *made, size_t made_size)
{
    char text[SHORTCUT_MAX_BYTES];
    int n = shortcut_format(target, text, sizeof text);
    if (n < 0)
        return n;
    /* Named as the target ("/" has no name: "Computer"), under a free
     * name: "Projects", then "Projects (2)" (free_destination). */
    char name[FILE_NAME_MAX];
    const char *base = path_is_root(target) ? "Computer" : path_name(target);
    if (snprintf(name, sizeof name, "%s%s", base, SHORTCUT_EXTENSION) >= (int)sizeof name)
        return -ENAMETOOLONG;
    char path[FILE_PATH_MAX];
    int err = free_destination(dir, name, false, false, path);
    if (err < 0)
        return err;
    err = file_save_atomic(path, text, (size_t)n);
    if (err < 0)
        return err;
    if (made != NULL)
        strlcpy(made, path, made_size);
    return 0;
}

int shortcut_resolve(const char *path, char *target, enum item_kind *kind)
{
    struct shortcut s;
    int err = shortcut_read(path, &s);
    if (err < 0)
        return err == -ENOENT ? -EIO : err;     /* -ENOENT is kept for "the target is gone" */
    struct file_info info;
    strlcpy(target, s.target, FILE_PATH_MAX);
    if (file_stat(s.target, &info) < 0)
        return -ENOENT;
    if (kind != NULL) {
        char folder[FILE_PATH_MAX];
        path_parent(s.target, folder);
        enum item_kind k = kind_for(folder, path_name(s.target), info.type);
        /* A shortcut to a shortcut is opened as a file, never followed:
         * no chains, no loops. */
        *kind = k == KIND_SHORTCUT ? KIND_FILE : k;
    }
    return 0;
}

uint32_t shortcut_target_bits(const char *path)
{
    char target[FILE_PATH_MAX];
    enum item_kind kind;
    if (shortcut_resolve(path, target, &kind) < 0)
        return 0;
    return ((uint32_t)kind + 1u) << ITEM_SHORTCUT_SHIFT;
}

enum item_kind item_shortcut_kind(const struct item *it)
{
    uint32_t k = it->attributes >> ITEM_SHORTCUT_SHIFT & 0xFF;
    return k == 0 || k > KIND_COUNT ? KIND_COUNT : (enum item_kind)(k - 1);
}

enum item_kind item_icon_kind(const struct item *it)
{
    if (it->kind != KIND_SHORTCUT)
        return (enum item_kind)it->kind;
    enum item_kind k = item_shortcut_kind(it);
    return k == KIND_COUNT ? KIND_FILE : k;
}
