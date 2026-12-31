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

/* ---- K481: the person's choices over a system theme ---- */

static void test_choices(const struct kui_theme *dark, const struct kui_theme *light)
{
    /* names: unique, found again, the end refused */
    for (uint32_t i = 0; i < KUI_ACCENT_COUNT; i++) {
        const char *name = kui_accent_name(i);
        CHECK(name != NULL && kui_accent_find(name) == (int)i, "accent %u's name", i);
    }
    CHECK(kui_accent_name(KUI_ACCENT_COUNT) == NULL, "a name past the end");
    CHECK(kui_accent_find("chartreuse") == -1 && kui_accent_find(NULL) == -1, "unknown found");
    CHECK(strcmp(kui_accent_name(0), "blue") == 0, "accent 0 is not blue");
    /* the swatches Settings shows: blue is the built-in accent, each other
     * its dark accent (what kui_theme_set_accent puts in on dark) */
    CHECK(kui_accent_swatch(0) == dark->color[KUI_C_ACCENT] &&
          kui_accent_swatch(KUI_ACCENT_COUNT) == dark->color[KUI_C_ACCENT], "blue's swatch");
    for (uint32_t i = 1; i < KUI_ACCENT_COUNT; i++) {
        struct kui_theme w = *dark;
        CHECK(kui_theme_set_accent(&w, i, true) == 0 &&
              kui_accent_swatch(i) == w.color[KUI_C_ACCENT], "accent %u's swatch", i);
    }

    /* blue is the themes' own: nothing changes */
    struct kui_theme t = *dark;
    CHECK(kui_theme_set_accent(&t, 0, true) == 0 && memcmp(&t, dark, sizeof t) == 0,
          "blue changed the dark theme");
    t = *dark;
    CHECK(kui_theme_set_accent(&t, KUI_ACCENT_COUNT, true) == -EINVAL &&
          memcmp(&t, dark, sizeof t) == 0, "accent past the end taken");

    /* every other accent: the measured promises, and only the accent's
     * tokens change, the selections keeping the theme's alpha */
    for (uint32_t i = 1; i < KUI_ACCENT_COUNT; i++)
        for (int d = 0; d < 2; d++) {
            const struct kui_theme *base = d ? dark : light;
            t = *base;
            CHECK(kui_theme_set_accent(&t, i, d) == 0, "accent %u refused", i);
            double on = contrast(t.color[KUI_C_ON_ACCENT], t.color[KUI_C_ACCENT]);
            double link = contrast(t.color[KUI_C_LINK], t.color[KUI_C_WINDOW]);
            CHECK(on >= (d ? 4.0 : 5.0), "%s %s: white on the accent %.2f", kui_accent_name(i),
                  d ? "dark" : "light", on);
            CHECK(link >= 4.5, "%s %s: link on the window %.2f", kui_accent_name(i),
                  d ? "dark" : "light", link);
            CHECK(t.color[KUI_C_ACCENT] != base->color[KUI_C_ACCENT], "%s unchanged",
                  kui_accent_name(i));
            static const enum kui_color_token keep_alpha[] = {
                KUI_C_FOCUS_RING, KUI_C_ROW_SELECTED, KUI_C_TILE_SELECTED, KUI_C_TEXT_SELECTION };
            for (size_t k = 0; k < sizeof keep_alpha / sizeof keep_alpha[0]; k++) {
                uint32_t c = t.color[keep_alpha[k]], b = base->color[keep_alpha[k]];
                CHECK((c >> 24) == (b >> 24) && (c & 0xFFFFFF) == (t.color[KUI_C_ACCENT] & 0xFFFFFF),
                      "%s: %s", kui_accent_name(i), kui_color_name(keep_alpha[k]));
            }
            int changed = 0;
            for (int c = 0; c < KUI_COLOR_COUNT; c++)
                changed += t.color[c] != base->color[c];
            CHECK(changed <= 9, "%s changed %d colours", kui_accent_name(i), changed);
            CHECK(memcmp(t.size, base->size, sizeof t.size) == 0 &&
                  memcmp(t.font, base->font, sizeof t.font) == 0, "accent touched sizes");
        }

    /* text size: 125% and 150% of every font, clamped at both ends */
    t = *dark;
    kui_theme_set_text_size(&t, 125);
    CHECK(t.font[KUI_F_BODY].size == 16 && t.font[KUI_F_CAPTION].size == 14 &&
          t.font[KUI_F_TITLE].size == 25, "125%%: %u %u %u", t.font[KUI_F_BODY].size,
          t.font[KUI_F_CAPTION].size, t.font[KUI_F_TITLE].size);
    t = *dark;
    kui_theme_set_text_size(&t, 50);
    CHECK(memcmp(&t, dark, sizeof t) == 0, "below 100%% changed the fonts");
    t = *dark;
    t.font[KUI_F_DISPLAY].size = KUI_THEME_FONT_MAX;
    kui_theme_set_text_size(&t, 900);
    CHECK(t.font[KUI_F_BODY].size == 26 && t.font[KUI_F_DISPLAY].size == KUI_THEME_FONT_MAX,
          "above 200%% not clamped: %u %u", t.font[KUI_F_BODY].size, t.font[KUI_F_DISPLAY].size);

    /* reduce motion: every motion 0, nothing else */
    t = *dark;
    kui_theme_reduce_motion(&t);
    for (int m = 0; m < KUI_MOTION_COUNT; m++)
        CHECK(t.motion[m] == 0, "motion %d left", m);
    CHECK(memcmp(t.color, dark->color, sizeof t.color) == 0, "reduce motion changed colours");
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: kui_test DARK.theme LIGHT.theme HIGH-CONTRAST.theme\n");
        return 2;
    }
    const struct kui_theme *builtin = kui_theme_builtin();
    struct kui_theme_error err;
    struct kui_theme partial_hc;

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

    /* TK9: high-contrast.theme == the built-in one, and every pair the
     * toolkit draws meets WCAG: text 7:1 (AAA), edges and graphics 3:1. */
    char *hc_text = read_file(argv[3], &n);
    struct kui_theme hc;
    r = kui_theme_parse(hc_text, n, NULL, &hc, &err);
    CHECK(r == 0, "high-contrast.theme refused: line %u: %s", err.line, err.message);
    if (r == 0) {
        const struct kui_theme *built = kui_theme_builtin_high_contrast();
        CHECK(memcmp(&hc, built, sizeof hc) == 0, "high-contrast.theme differs from the built-in");
        for (int i = 0; i < KUI_COLOR_COUNT; i++)
            CHECK(hc.color[i] == built->color[i], "high contrast %s: %08X, built in %08X",
                  kui_color_name(i), hc.color[i], built->color[i]);
        CHECK(strcmp(hc.name, "High contrast black") == 0, "high contrast name %s", hc.name);
        CHECK(kui_theme_is_high_contrast(&hc) && !kui_theme_is_high_contrast(&dark) &&
              !kui_theme_is_high_contrast(&light) && !kui_theme_is_high_contrast(NULL),
              "contrast = high not read");
        for (int i = 0; i < KUI_SIZE_COUNT; i++)
            CHECK(hc.size[i] == builtin->size[i], "high contrast size %s differs", kui_size_name(i));
        /* no see-through faces: only the shadows (clear) and the dim behind
         * a dialog have an alpha */
        for (int i = 0; i < KUI_COLOR_COUNT; i++) {
            bool clear = i == KUI_C_KNOB_SHADOW || i == KUI_C_FLYOUT_SHADOW ||
                         i == KUI_C_DIALOG_SHADOW || i == KUI_C_WINDOW_SHADOW ||
                         i == KUI_C_WINDOW_SHADOW_AWAY;
            if (clear)
                CHECK((hc.color[i] >> 24) == 0, "high contrast %s isn't clear", kui_color_name(i));
            else if (i != KUI_C_DIM)
                CHECK((hc.color[i] >> 24) == 0xFF, "high contrast %s is see-through",
                      kui_color_name(i));
        }
        static const struct { enum kui_color_token ink, ground; double least; } pairs[] = {
            /* text on what it sits on: 7:1 */
            { KUI_C_TEXT, KUI_C_WINDOW, 7 }, { KUI_C_TEXT_2, KUI_C_WINDOW, 7 },
            { KUI_C_TEXT_3, KUI_C_WINDOW, 7 }, { KUI_C_DISABLED, KUI_C_WINDOW, 7 },
            { KUI_C_LINK, KUI_C_WINDOW, 7 }, { KUI_C_LINK_HOVER, KUI_C_WINDOW, 7 },
            { KUI_C_GOOD, KUI_C_WINDOW, 7 }, { KUI_C_WARNING, KUI_C_WINDOW, 7 },
            { KUI_C_DANGER, KUI_C_WINDOW, 7 }, { KUI_C_AGENT, KUI_C_WINDOW, 7 },
            { KUI_C_TEXT, KUI_C_CARD, 7 }, { KUI_C_TEXT, KUI_C_DIALOG, 7 },
            { KUI_C_TEXT, KUI_C_FLYOUT, 7 }, { KUI_C_TEXT, KUI_C_SIDEBAR, 7 },
            { KUI_C_TEXT, KUI_C_TOOLBAR, 7 }, { KUI_C_TEXT, KUI_C_EDITOR, 7 },
            { KUI_C_TEXT, KUI_C_HOVER, 7 }, { KUI_C_TEXT, KUI_C_PRESSED, 7 },
            { KUI_C_TEXT, KUI_C_BUTTON, 7 }, { KUI_C_TEXT, KUI_C_BUTTON_HOVER, 7 },
            { KUI_C_TEXT, KUI_C_BUTTON_PRESSED, 7 }, { KUI_C_TEXT, KUI_C_BOX, 7 },
            { KUI_C_TEXT, KUI_C_BOX_HOVER, 7 }, { KUI_C_TEXT, KUI_C_BOX_FOCUSED, 7 },
            { KUI_C_TEXT, KUI_C_FIELD, 7 }, { KUI_C_TEXT, KUI_C_ROW_CHOSEN, 7 },
            { KUI_C_TEXT, KUI_C_WEEKEND, 7 }, { KUI_C_TEXT, KUI_C_SUGGESTION, 7 },
            { KUI_C_TEXT, KUI_C_PANEL, 7 }, { KUI_C_TEXT, KUI_C_PANEL_PILL, 7 },
            { KUI_C_TEXT, KUI_C_TITLE_BAR, 7 }, { KUI_C_TEXT, KUI_C_TITLE_BAR_AWAY, 7 },
            { KUI_C_TEXT, KUI_C_ISLAND, 7 }, { KUI_C_TEXT_2, KUI_C_ISLAND, 7 },
            { KUI_C_DISABLED, KUI_C_HOVER, 7 }, { KUI_C_LINK, KUI_C_HOVER, 7 },
            { KUI_C_ON_ACCENT, KUI_C_ACCENT, 7 }, { KUI_C_ON_ACCENT, KUI_C_ACCENT_HOVER, 7 },
            { KUI_C_ON_ACCENT, KUI_C_ACCENT_PRESSED, 7 }, { KUI_C_ON_ACCENT, KUI_C_MENU_HOVER, 7 },
            { KUI_C_ON_ACCENT, KUI_C_ROW_SELECTED, 7 }, { KUI_C_ON_ACCENT, KUI_C_TILE_SELECTED, 7 },
            { KUI_C_ON_ACCENT, KUI_C_ROW_SELECTED_AWAY, 7 }, { KUI_C_ON_ACCENT, KUI_C_TAB_CHOSEN, 7 },
            { KUI_C_ON_ACCENT, KUI_C_TEXT_SELECTION, 7 },
            { KUI_C_ON_ACCENT, KUI_C_TEXT_SELECTION_AWAY, 7 },
            { KUI_C_ON_ACCENT, KUI_C_BUTTON_DANGER, 7 },
            { KUI_C_ON_ACCENT, KUI_C_BUTTON_DANGER_HOVER, 7 },
            { KUI_C_ON_ACCENT, KUI_C_BUTTON_DANGER_PRESSED, 7 },
            { KUI_C_ON_ACCENT, KUI_C_WARNING, 7 }, { KUI_C_ON_ACCENT, KUI_C_DANGER, 7 },
            /* the resource colours are legend text too */
            { KUI_C_RESOURCE_CPU, KUI_C_WINDOW, 7 }, { KUI_C_RESOURCE_MEMORY, KUI_C_WINDOW, 7 },
            { KUI_C_RESOURCE_DISK, KUI_C_WINDOW, 7 }, { KUI_C_RESOURCE_NETWORK, KUI_C_WINDOW, 7 },
            { KUI_C_RESOURCE_GPU, KUI_C_WINDOW, 7 },
            { KUI_C_RESOURCE_TEMPERATURE, KUI_C_WINDOW, 7 },
            { KUI_C_RESOURCE_SOUND, KUI_C_WINDOW, 7 },
            { KUI_C_RESOURCE_BATTERY, KUI_C_WINDOW, 7 },
            /* edges, the ring, tracks, knobs and lines: 3:1 */
            { KUI_C_FOCUS_RING, KUI_C_WINDOW, 3 }, { KUI_C_CARD_BORDER, KUI_C_WINDOW, 3 },
            { KUI_C_SEPARATOR, KUI_C_WINDOW, 3 }, { KUI_C_TOOLBAR_LINE, KUI_C_WINDOW, 3 },
            { KUI_C_BOX_EDGE, KUI_C_BOX, 3 }, { KUI_C_BOX_BOTTOM, KUI_C_BOX, 3 },
            { KUI_C_FIELD_BORDER, KUI_C_FIELD, 3 }, { KUI_C_DIALOG_BORDER, KUI_C_WINDOW, 3 },
            { KUI_C_WINDOW_EDGE, KUI_C_WINDOW, 3 }, { KUI_C_WINDOW_EDGE_AWAY, KUI_C_WINDOW, 3 },
            { KUI_C_PANEL_EDGE, KUI_C_PANEL, 3 }, { KUI_C_ACCENT, KUI_C_WINDOW, 3 },
            { KUI_C_ISLAND_EDGE, KUI_C_ISLAND, 3 }, { KUI_C_PRIVACY_EDGE, KUI_C_ISLAND, 3 },
            { KUI_C_SWITCH_OFF, KUI_C_WINDOW, 3 }, { KUI_C_SWITCH_KNOB, KUI_C_SWITCH_OFF, 3 },
            { KUI_C_SWITCH_KNOB_OFF, KUI_C_WINDOW, 3 }, { KUI_C_SLIDER_TRACK, KUI_C_WINDOW, 3 },
            { KUI_C_PROGRESS_TRACK, KUI_C_WINDOW, 3 }, { KUI_C_ACCENT, KUI_C_PROGRESS_TRACK, 3 },
            { KUI_C_ACCENT, KUI_C_SLIDER_TRACK, 3 }, { KUI_C_KNOB, KUI_C_SLIDER_TRACK, 3 },
            { KUI_C_KNOB_OFF, KUI_C_WINDOW, 3 }, { KUI_C_SCROLL_THUMB, KUI_C_WINDOW, 3 },
            { KUI_C_GRID_LINE, KUI_C_WINDOW, 3 }, { KUI_C_CELL_LINE, KUI_C_WINDOW, 3 },
            { KUI_C_SHARE_LINE, KUI_C_SHARE_GROUND, 3 }, { KUI_C_EMPTY_GLYPH, KUI_C_WINDOW, 3 },
            { KUI_C_FOCUS_RING, KUI_C_ROW_CHOSEN, 3 }, { KUI_C_ACCENT, KUI_C_ROW_CHOSEN, 3 },
        };
        for (size_t k = 0; k < sizeof pairs / sizeof pairs[0]; k++) {
            double c = contrast(hc.color[pairs[k].ink], hc.color[pairs[k].ground]);
            CHECK(c >= pairs[k].least, "high contrast %s on %s: %.2f:1, needs %.0f:1",
                  kui_color_name(pairs[k].ink), kui_color_name(pairs[k].ground), c,
                  pairs[k].least);
        }
        /* eight resource colours, eight different ones */
        for (int a = KUI_C_RESOURCE_CPU; a <= KUI_C_RESOURCE_BATTERY; a++)
            for (int b = a + 1; b <= KUI_C_RESOURCE_BATTERY; b++)
                CHECK(hc.color[a] != hc.color[b], "high contrast %s = %s", kui_color_name(a),
                      kui_color_name(b));
        /* disabled is not any status colour: it must read as disabled only */
        CHECK(hc.color[KUI_C_DISABLED] != hc.color[KUI_C_GOOD] &&
              hc.color[KUI_C_DISABLED] != hc.color[KUI_C_ACCENT] &&
              hc.color[KUI_C_DISABLED] != hc.color[KUI_C_LINK], "disabled shares a colour");
    }
    /* contrast = normal | high, once */
    r = parse("kui-theme 1\ncontrast = high\n", builtin, &partial_hc, &err);
    CHECK(r == 0 && kui_theme_is_high_contrast(&partial_hc), "contrast = high refused");
    r = parse("kui-theme 1\ncontrast = normal\n", &partial_hc, &partial_hc, &err);
    CHECK(r == 0 && !kui_theme_is_high_contrast(&partial_hc), "contrast = normal refused");
    check_refused("kui-theme 1\ncontrast = loud\n", 2, "contrast word");
    check_refused("kui-theme 1\ncontrast = high\ncontrast = high\n", 3, "contrast twice");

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

    test_choices(&dark, &light);

    free(dark_text);
    free(light_text);
    free(hc_text);
    if (failures == 0)
        printf("kui themes: all checks passed (%d colours, %d sizes, %d fonts, %d motions)\n",
               KUI_COLOR_COUNT, KUI_SIZE_COUNT, KUI_FONT_COUNT, KUI_MOTION_COUNT);
    return failures == 0 ? 0 : 1;
}
