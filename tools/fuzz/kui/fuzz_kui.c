/*
 * fuzz_kui.c - Kovalen UI's theme reader (user/kui/theme.c) under the
 * fuzzer (tools/fuzz/kui/fuzz.mk). A theme file is outside input (the boot
 * image now, an app's package later), so every byte string must be either
 * refused cleanly or read into a theme that keeps the format's promises.
 *
 * Each input is read twice: as a whole theme (no base) and over the
 * built-in one. Besides the sanitizers (an exact-size copy, so a read one
 * byte past the end is caught), it traps when:
 *   - a refusal changes the output, or gives no message;
 *   - an accepted theme's name isn't 1-47 printable characters ended by
 *     NUL, or a size, font or motion is outside its range;
 *   - the same input gives a different answer the second time.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "kui/theme.h"

static void check_theme(const struct kui_theme *t)
{
    size_t n = strnlen(t->name, sizeof t->name);
    if (n == 0 || n >= sizeof t->name)
        abort();
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)t->name[i] < 0x20 || (unsigned char)t->name[i] > 0x7E)
            abort();
    for (int i = 0; i < KUI_SIZE_COUNT; i++)
        if (t->size[i] > KUI_THEME_SIZE_MAX)
            abort();
    for (int i = 0; i < KUI_FONT_COUNT; i++)
        if (t->font[i].style > KUI_FONT_MONO || t->font[i].size < KUI_THEME_FONT_MIN ||
            t->font[i].size > KUI_THEME_FONT_MAX)
            abort();
    for (int i = 0; i < KUI_MOTION_COUNT; i++)
        if (t->motion[i] > KUI_THEME_MOTION_MAX)
            abort();
}

static void one(const char *text, size_t size, const struct kui_theme *base)
{
    struct kui_theme out, again, before;
    struct kui_theme_error err, err2;
    memset(&out, 0xA5, sizeof out);
    before = out;
    int r = kui_theme_parse(text, size, base, &out, &err);
    if (r < 0) {
        if (memcmp(&out, &before, sizeof out) != 0 || err.message[0] == '\0' ||
            memchr(err.message, '\0', sizeof err.message) == NULL)
            abort();
    } else {
        if (r != 0)
            abort();
        check_theme(&out);
    }
    memset(&again, 0xA5, sizeof again);
    int r2 = kui_theme_parse(text, size, base, &again, &err2);
    if (r2 != r || memcmp(&out, &again, sizeof out) != 0)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *copy = malloc(size > 0 ? size : 1);
    if (copy == NULL)
        abort();
    memcpy(copy, data, size);
    one(copy, size, NULL);
    one(copy, size, kui_theme_builtin());
    free(copy);
    return 0;
}
