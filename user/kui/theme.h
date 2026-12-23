/*
 * theme.h - a Kovalen UI theme: every token's value (tokens.h), read from
 * a theme file (res/themes/NAME.theme) or built in.
 *
 * A theme file comes from the boot image or, later, from an app's package
 * (TOOLKIT.md section 6b): either way it is input, checked completely
 * before any of it is used (theme.c says what is refused). The parser
 * allocates nothing and touches only what it is given, so it is safe in
 * any program and under the host's fuzzer (tools/fuzz/kui).
 *
 *   struct kui_theme t;
 *   struct kui_theme_error e;
 *   if (kui_theme_parse(text, length, NULL, &t, &e) < 0)
 *       printf("line %u: %s\n", e.line, e.message);   // and use the built-in
 *
 * With `base` NULL the file must give every token (a system theme). With
 * a base, the file starts from it and may give only some tokens (an app's
 * theme over the system's, section 6b).
 */
#ifndef KUI_THEME_H
#define KUI_THEME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "kui/tokens.h"

#define KUI_THEME_VERSION     1         /* what "kui-theme N" this reader knows */
#define KUI_THEME_FILE_MAX    (64u * 1024u)
#define KUI_THEME_LINE_MAX    200
#define KUI_THEME_NAME_MAX    48
#define KUI_THEME_SIZE_MAX    512       /* points */
#define KUI_THEME_FONT_MIN    6
#define KUI_THEME_FONT_MAX    200
#define KUI_THEME_MOTION_MAX  2000      /* ms */

enum kui_font_style { KUI_FONT_SANS, KUI_FONT_SANS_BOLD, KUI_FONT_MONO };

struct kui_font_spec {
    uint8_t style;                      /* enum kui_font_style */
    uint8_t size;                       /* points */
};

struct kui_theme {
    char     name[KUI_THEME_NAME_MAX];
    uint32_t color[KUI_COLOR_COUNT];    /* 0xAARRGGBB, not premultiplied */
    uint16_t size[KUI_SIZE_COUNT];
    struct kui_font_spec font[KUI_FONT_COUNT];
    uint16_t motion[KUI_MOTION_COUNT];
    uint32_t flags;                     /* 1.5: KUI_THEME_HIGH_CONTRAST       */
};
/* 1.5 (TK9): a theme for people who need strong contrast (its file says
 * "contrast = high"). Under it kui draws with forced colours: a colour a
 * program gives as 0xAARRGGBB gives way to the theme's colour for that
 * role, text always contrasts with what it sits on, a disabled control is
 * drawn as disabled, and the focus ring always shows (docs/TOOLKIT.md
 * "Built in 1.5"). */
#define KUI_THEME_HIGH_CONTRAST (1u << 0)

/* Where and why a file was refused. */
struct kui_theme_error {
    uint32_t line;                      /* 1-based; 0: the file as a whole */
    char     message[96];
};

/* Read a theme file of `length` bytes (not NUL-terminated). 0 and *out
 * filled, or -EINVAL / -E2BIG with *err saying where and why; *out is
 * then left as it was. */
int kui_theme_parse(const char *text, size_t length, const struct kui_theme *base,
                    struct kui_theme *out, struct kui_theme_error *err);

/* The dark theme compiled in (tokens.h's defaults): what is drawn when no
 * theme file can be read, so a broken /res never leaves a program without
 * a look. */
const struct kui_theme *kui_theme_builtin(void);
/* 1.5: "High contrast black" compiled in (res/themes/high-contrast.theme
 * has the same values): what kui_app_follow draws with while the person
 * has High contrast on, whatever else is chosen. */
const struct kui_theme *kui_theme_builtin_high_contrast(void);
/* 1.5: is `t` a high-contrast theme (KUI_THEME_HIGH_CONTRAST)? For a
 * custom painter, which is given the theme: draw with its tokens, and
 * leave out decoration that would lower contrast. False for NULL. */
bool kui_theme_is_high_contrast(const struct kui_theme *t);

/* ---- The person's choices (K481: Settings > Appearance and
 * Accessibility), applied over a system theme by kui_run. ---- */

/* The accent colours offered: 0 is Blue, the themes' own (kept as the
 * theme file has it); each other one has a dark and a light set, chosen
 * by measurement (white on the accent at least 4.0:1 on dark and 5.0:1
 * on light, links at least 4.5:1 on the window; theme.c). */
#define KUI_ACCENT_COUNT 8
/* The accent's name ("blue", "purple" ...): what the settings file says;
 * NULL past the end. */
const char *kui_accent_name(uint32_t accent);
/* The number of a name, or -1. */
int kui_accent_find(const char *name);
/* The accent's colour on the dark theme, to show it as a swatch (Settings
 * > Appearance); Blue (and anything past the end) is the built-in one. */
uint32_t kui_accent_swatch(uint32_t accent);
/* Accent `accent` into `t`: the accent, its hover and pressed, the links,
 * and the colour (not the alpha) of the focus ring and the selections.
 * `dark` picks the set; accent 0 leaves `t` as it is. 0, or -EINVAL past
 * the end (t unchanged). */
int kui_theme_set_accent(struct kui_theme *t, uint32_t accent, bool dark);
/* Text size: every font token's size times percent / 100 (100 to 200;
 * others are clamped), rounded, at most KUI_THEME_FONT_MAX. The fonts are
 * drawn at the nearest size gfx has (gfx/font.h). */
void kui_theme_set_text_size(struct kui_theme *t, uint32_t percent);
/* Reduce motion: every motion token 0 (nothing slides or fades). */
void kui_theme_reduce_motion(struct kui_theme *t);

/* A token's name ("accent"), for messages and the catalogue; NULL if the
 * number is out of range. */
const char *kui_color_name(enum kui_color_token t);
const char *kui_size_name(enum kui_size_token t);
const char *kui_font_name(enum kui_font_token t);
const char *kui_motion_name(enum kui_motion_token t);

#endif
