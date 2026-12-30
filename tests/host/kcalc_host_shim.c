/*
 * kcalc_host_shim.c - what KCalculator calls of Kovalen's user library
 * that the build machine doesn't have, for tests/host/kcalc_test.c: the
 * clipboard (in memory, so copy and paste can be checked) and the
 * settings (none stored: settings_open gives NULL, which the real
 * library also gives when there is no settings folder, and every getter
 * then returns its fallback). The self-test never saves its settings
 * (kc_app's selftest flag). file_save_atomic is the one file call: keep.c's
 * round trip in the self-test writes the history file with it, here with
 * stdio (a temporary file renamed over the old, as the real one does).
 */
#include <stdbool.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "clipboard.h"
#include "settings.h"

static char *clip;
static size_t clip_len;

int clipboard_put_text(const char *text, size_t length)
{
    char *copy = malloc(length + 1);
    if (copy == NULL)
        return -12;
    memcpy(copy, text, length);
    copy[length] = '\0';
    free(clip);
    clip = copy;
    clip_len = length;
    return 0;
}

char *clipboard_get_text(size_t *length, int *error)
{
    if (clip == NULL) {
        if (error != NULL)
            *error = -2;
        return NULL;
    }
    char *copy = malloc(clip_len + 1);
    if (copy == NULL)
        return NULL;
    memcpy(copy, clip, clip_len + 1);
    *length = clip_len;
    return copy;
}

struct settings *settings_open(const char *domain) { (void)domain; return NULL; }
void settings_close(struct settings *s) { (void)s; }
const char *settings_get_string(struct settings *s, const char *section, const char *key,
                                const char *fallback)
{ (void)s; (void)section; (void)key; return fallback; }
int64_t settings_get_int_in(struct settings *s, const char *section, const char *key,
                            int64_t fallback, int64_t min, int64_t max)
{ (void)s; (void)section; (void)key; (void)min; (void)max; return fallback; }
bool settings_get_bool(struct settings *s, const char *section, const char *key, bool fallback)
{ (void)s; (void)section; (void)key; return fallback; }
int settings_set_string(struct settings *s, const char *section, const char *key,
                        const char *value)
{ (void)s; (void)section; (void)key; (void)value; return -22; }
int settings_set_int(struct settings *s, const char *section, const char *key, int64_t value)
{ (void)s; (void)section; (void)key; (void)value; return -22; }
int settings_set_bool(struct settings *s, const char *section, const char *key, bool value)
{ (void)s; (void)section; (void)key; (void)value; return -22; }
int settings_save(struct settings *s) { (void)s; return -22; }
int settings_remove(struct settings *s, const char *section, const char *key)
{ (void)s; (void)section; (void)key; return -22; }

int file_save_atomic(const char *path, const void *data, size_t size)
{
    char temp[512];
    if (snprintf(temp, sizeof temp, "%s.new", path) >= (int)sizeof temp)
        return -ENAMETOOLONG;
    FILE *f = fopen(temp, "wb");
    if (f == NULL)
        return -errno;
    bool ok = fwrite(data, 1, size, f) == size;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(temp, path) != 0) {
        remove(temp);
        return -EIO;
    }
    return 0;
}
