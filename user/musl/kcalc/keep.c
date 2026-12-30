/*
 * keep.c - what KCalculator keeps across restarts beyond its settings
 * (K946): the history and the expressions being worked on.
 *
 * The history may hold what the person doesn't want kept, so it is kept
 * only while "Keep history after closing" is on (the ⋯ menu; the setting
 * [history] keep in the person's own settings file, off until they turn it
 * on), and only in their own settings folder (/config, which no other
 * account reads). Turning it off, or Clear history, removes the file and
 * the kept expressions at once.
 *
 * The history is a file of its own, /config/kcalc-history.txt, in
 * history.c's text form; it is written whole with file_save_atomic, so a
 * power cut leaves the old file or the new one, never a mix
 * (docs/SAFE_SAVING.md). It is read as hostile: at most
 * SCI_HISTORY_FILE_MAX bytes, every line checked (history.c), and a file
 * that is not ours is left alone and not loaded.
 *
 * The expressions (the Scientific view's, and the Basic view's value with
 * its line) go in the settings domain "kcalc", section [state], saved with
 * the other settings (app.c).
 */
#include "app.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int keep_path(const struct kc_app *a, char *out, size_t cap)
{
    int n = snprintf(out, cap, "%s/%s", a->keep_folder, KC_KEEP_FILE);
    return n > 0 && (size_t)n < cap ? 0 : -ENAMETOOLONG;
}

int kc_keep_load(struct kc_app *a)
{
    char path[160];
    int err = keep_path(a, path, sizeof path);
    if (err < 0)
        return err;
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return errno == ENOENT ? 0 : -errno;
    /* one byte more than allowed: a longer file is seen as too long, not
     * cut and read in part */
    static char text[SCI_HISTORY_FILE_MAX + 1];
    size_t n = fread(text, 1, sizeof text, f);
    bool failed = ferror(f) != 0;
    fclose(f);
    if (failed)
        return -EIO;
    if (n > SCI_HISTORY_FILE_MAX)
        return -EFBIG;
    return sci_history_from_text(&a->sci, text, n) < 0 ? -EINVAL : 0;
}

int kc_keep_save(const struct kc_app *a)
{
    char path[160];
    int err = keep_path(a, path, sizeof path);
    if (err < 0)
        return err;
    static char text[SCI_HISTORY_FILE_MAX];
    size_t n = sci_history_to_text(&a->sci, text, sizeof text);
    if (n == 0)
        return -ENOSPC;                 /* can't be: 40 lines always fit */
    return file_save_atomic(path, text, n);
}

int kc_keep_forget(const struct kc_app *a)
{
    char path[160];
    int err = keep_path(a, path, sizeof path);
    if (err < 0)
        return err;
    if (remove(path) == 0 || errno == ENOENT)
        return 0;
    return -errno;
}
