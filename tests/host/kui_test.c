/*
 * kui_test.c - host checks for Kovalen UI's theme reader (user/kui/theme.c),
 * built with -Wall -Wextra -Werror and ASan/UBSan (GNUmakefile,
 * kui-host-test).
 *
 *   kui_test DARK.theme LIGHT.theme
 *
 * - dark.theme gives exactly the built-in values (tokens.h): the file and
 *   the compiled-in fallback can't drift apart.
 * - light.theme is complete, and its text colours keep WCAG AA contrast
 *   (4.5:1) on its window, card and editor backgrounds.
 * - every token has a name, every name is unique.
 * - each kind of bad file is refused with the right line, and a refusal
 *   leaves the output untouched; a partial file over a base changes only
 *   what it names.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "kui/theme.h"

static int failures;

#define CHECK(cond, ...) do {                                           \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

static char *read_file(const char *path, size_t *length)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        perror(path);
        exit(2);
    }
    char *buf = malloc(KUI_THEME_FILE_MAX + 2);
    if (buf == NULL)
        exit(2);
    *length = fread(buf, 1, KUI_THEME_FILE_MAX + 1, f);
    fclose(f);
    return buf;
}

static double channel(uint32_t c, int shift)
{
    double v = ((c >> shift) & 0xFF) / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static double luminance(uint32_t c)
{
    return 0.2126 * channel(c, 16) + 0.7152 * channel(c, 8) + 0.0722 * channel(c, 0);
}

static double contrast(uint32_t a, uint32_t b)
{
    double la = luminance(a), lb = luminance(b);
    return la > lb ? (la + 0.05) / (lb + 0.05) : (lb + 0.05) / (la + 0.05);
}

/* Parse a NUL-terminated test text; returns the result, fills err. */
static int parse(const char *text, const struct kui_theme *base, struct kui_theme *out,
                 struct kui_theme_error *err)
{
    return kui_theme_parse(text, strlen(text), base, out, err);
}

static void check_refused(const char *text, uint32_t line, const char *why)
{
    struct kui_theme out, before;
    struct kui_theme_error err;
    memset(&out, 0x5A, sizeof out);
    before = out;
    int r = parse(text, kui_theme_builtin(), &out, &err);
    CHECK(r == -EINVAL, "%s: accepted (%d)", why, r);
    CHECK(err.line == line, "%s: line %u, expected %u (%s)", why, err.line, line, err.message);
    CHECK(err.message[0] != '\0', "%s: no message", why);
    CHECK(memcmp(&out, &before, sizeof out) == 0, "%s: output changed on refusal", why);
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: kui_test DARK.theme LIGHT.theme\n");
        return 2;
    }
    const struct kui_theme *builtin = kui_theme_builtin();
    struct kui_theme_error err;

    /* Names: present, unique, out of range is NULL. */
    for (int i = 0; i < KUI_COLOR_COUNT; i++) {
        CHECK(kui_color_name(i) != NULL, "colour %d has no name", i);
        for (int j = 0; j < i; j++)
            CHECK(strcmp(kui_color_name(i), kui_color_name(j)) != 0, "colour name twice");
    }
    for (int i = 0; i < KUI_SIZE_COUNT; i++)
        for (int j = 0; j < i; j++)
            CHECK(strcmp(kui_size_name(i), kui_size_name(j)) != 0, "size name twice");
    CHECK(kui_color_name(KUI_COLOR_COUNT) == NULL, "colour out of range has a name");
    CHECK(kui_size_name(KUI_SIZE_COUNT) == NULL, "size out of range has a name");
    CHECK(kui_font_name(KUI_FONT_COUNT) == NULL, "font out of range has a name");
    CHECK(kui_motion_name(KUI_MOTION_COUNT) == NULL, "motion out of range has a name");

    /* dark.theme == built-in. */
    size_t n;
    char *dark_text = read_file(argv[1], &n);
    struct kui_theme dark;
    int r = kui_theme_parse(dark_text, n, NULL, &dark, &err);
    CHECK(r == 0, "dark.theme refused: line %u: %s", err.line, err.message);
    if (r == 0) {
        CHECK(strcmp(dark.name, "Dark") == 0, "dark name is %s", dark.name);
        for (int i = 0; i < KUI_COLOR_COUNT; i++)
            CHECK(dark.color[i] == builtin->color[i], "dark %s: %08X, built in %08X",
                  kui_color_name(i), dark.color[i], builtin->color[i]);
        for (int i = 0; i < KUI_SIZE_COUNT; i++)
            CHECK(dark.size[i] == builtin->size[i], "dark size %s differs", kui_size_name(i));
        for (int i = 0; i < KUI_FONT_COUNT; i++)
            CHECK(dark.font[i].style == builtin->font[i].style &&
                  dark.font[i].size == builtin->font[i].size, "dark font %s differs",
                  kui_font_name(i));
        for (int i = 0; i < KUI_MOTION_COUNT; i++)
            CHECK(dark.motion[i] == builtin->motion[i], "dark motion %s differs",
                  kui_motion_name(i));
    }

    /* light.theme complete, and readable. */
    char *light_text = read_file(argv[2], &n);
    struct kui_theme light;
    r = kui_theme_parse(light_text, n, NULL, &light, &err);
    CHECK(r == 0, "light.theme refused: line %u: %s", err.line, err.message);
    if (r == 0) {
        static const enum kui_color_token texts[] = { KUI_C_TEXT, KUI_C_TEXT_2, KUI_C_TEXT_3 };
        static const enum kui_color_token grounds[] = { KUI_C_WINDOW, KUI_C_CARD, KUI_C_EDITOR };
        for (size_t t = 0; t < sizeof texts / sizeof texts[0]; t++)
            for (size_t g = 0; g < sizeof grounds / sizeof grounds[0]; g++) {
                double c = contrast(light.color[texts[t]], light.color[grounds[g]]);
                CHECK(c >= 4.5, "light %s on %s: %.2f:1", kui_color_name(texts[t]),
                      kui_color_name(grounds[g]), c);
            }
        double c = contrast(light.color[KUI_C_ON_ACCENT], light.color[KUI_C_ACCENT]);
        CHECK(c >= 4.5, "light on-accent on accent: %.2f:1", c);
    }

    /* Partial over a base: only what's named changes. */
    struct kui_theme partial;
    r = parse("# app theme\nkui-theme 1\ncolor.accent = #FF0000\nsize.radius = 8\n",
              builtin, &partial, &err);
    CHECK(r == 0, "partial refused: %s", err.message);
    if (r == 0) {
        CHECK(partial.color[KUI_C_ACCENT] == 0xFFFF0000u, "accent not set");
        CHECK(strcmp(partial.name, builtin->name) == 0, "name changed");
        struct kui_theme expect = *builtin;
        expect.color[KUI_C_ACCENT] = 0xFFFF0000u;
        expect.size[KUI_S_RADIUS] = 8;
        CHECK(memcmp(&partial, &expect, sizeof expect) == 0, "partial changed more");
    }
    /* #RRGGBBAA: alpha moves to the top byte; CRLF and tabs are fine. */
    r = parse("kui-theme 1\r\n\tcolor.hover\t=\t#11223344\r\n", builtin, &partial, &err);
    CHECK(r == 0 && partial.color[KUI_C_HOVER] == 0x44112233u, "RRGGBBAA wrong (%d)", r);
    r = parse("kui-theme 1\nfont.body = mono 14\nmotion.short = 0\n", builtin, &partial, &err);
    CHECK(r == 0, "font/motion refused: %s", err.message);

    /* Refusals. */
    check_refused("", 0, "empty");
    check_refused("# only a comment\n", 0, "comment only");
    check_refused("kui-theme 2\n", 1, "newer version");
    check_refused("kui-theme\n", 1, "no version");
    check_refused("hello\n", 1, "not a theme");
    check_refused("kui-theme 1\ncolor.nope = #000000\n", 2, "unknown colour");
    check_refused("kui-theme 1\nshade.accent = #000000\n", 2, "unknown kind");
    check_refused("kui-theme 1\naccent = #000000\n", 2, "no kind");
    check_refused("kui-theme 1\ncolor.accent #000000\n", 2, "no equals");
    check_refused("kui-theme 1\ncolor.accent = #00000\n", 2, "short colour");
    check_refused("kui-theme 1\ncolor.accent = #00000G\n", 2, "bad hex");
    check_refused("kui-theme 1\ncolor.accent = 000000\n", 2, "no hash");
    check_refused("kui-theme 1\n\ncolor.accent = #000000\ncolor.accent = #000000\n", 4,
                  "twice");
    check_refused("kui-theme 1\nsize.radius = 513\n", 2, "size too big");
    check_refused("kui-theme 1\nsize.radius = -1\n", 2, "negative size");
    check_refused("kui-theme 1\nsize.radius = 99999\n", 2, "five digits");
    check_refused("kui-theme 1\nfont.body = sans 5\n", 2, "font too small");
    check_refused("kui-theme 1\nfont.body = sans 201\n", 2, "font too big");
    check_refused("kui-theme 1\nfont.body = serif 13\n", 2, "font style");
    check_refused("kui-theme 1\nfont.body = sans\n", 2, "font no size");
    check_refused("kui-theme 1\nmotion.short = 2001\n", 2, "motion too long");
    check_refused("kui-theme 1\nname =\n", 2, "empty name");
    check_refused("kui-theme 1\nname = 0123456789012345678901234567890123456789012345678\n", 2,
                  "long name");
    check_refused("kui-theme 1\nname = a\nname = b\n", 3, "name twice");
    check_refused("kui-theme 1\ncolor.accent = #000000\x01\n", 2, "control byte");
    {
        char line[400];
        memset(line, 'a', sizeof line);
        memcpy(line, "kui-theme 1\n# ", 14);
        line[sizeof line - 1] = '\0';
        check_refused(line, 2, "long line");
    }
    {
        static const char nul[] = "kui-theme 1\nname = a\0b\n";
        struct kui_theme out = *builtin;
        r = kui_theme_parse(nul, sizeof nul - 1, builtin, &out, &err);
        CHECK(r == -EINVAL && err.line == 2, "NUL accepted (%d, line %u)", r, err.line);
    }
    {
        struct kui_theme out;
        char *big = calloc(1, KUI_THEME_FILE_MAX + 1);
        if (big == NULL)
            return 2;
        r = kui_theme_parse(big, KUI_THEME_FILE_MAX + 1, builtin, &out, &err);
        CHECK(r == -E2BIG, "oversized file: %d", r);
        free(big);
    }
    /* A whole theme with one token missing names it. */
    {
        struct kui_theme out;
        r = parse("kui-theme 1\nname = x\n", NULL, &out, &err);
        CHECK(r == -EINVAL && strstr(err.message, "window") != NULL,
              "missing token not named: %s", err.message);
    }
    CHECK(kui_theme_parse(NULL, 0, NULL, &dark, &err) == -EINVAL, "NULL text accepted");

    free(dark_text);
    free(light_text);
    if (failures == 0)
        printf("kui themes: all checks passed (%d colours, %d sizes, %d fonts, %d motions)\n",
               KUI_COLOR_COUNT, KUI_SIZE_COUNT, KUI_FONT_COUNT, KUI_MOTION_COUNT);
    return failures == 0 ? 0 : 1;
}
