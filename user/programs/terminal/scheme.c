/*
 * scheme.c - the Terminal's colour schemes. See terminal.h.
 *
 * A scheme gives the 16 colours programs choose from with escape codes
 * (ESC [ 31 m is "red" - which red is the scheme's), the text and
 * background colours, and the cursor, selection and find highlights.
 *
 *   pantheon         the desktop's own dark grey (look/look.h), with its
 *                    blue accent for selections: the default
 *   campbell         Windows Terminal's default
 *   one-half-dark    the popular editor theme
 *   solarized-dark   Ethan Schoonover's palette - its "bright" colours
 *                    are made brighter than the original's greys, which
 *                    are hard to read on its blue background (the shell's
 *                    prompt is bright green and red)
 *
 * HIGH CONTRAST (TK9, K582): while the person has it on, the scheme's
 * ground, text, cursor, selection and find marks give way to the
 * high-contrast theme's tokens (scheme_for_contrast); the 16 colours are
 * what programs print in - content - and stay, as Windows Terminal keeps
 * a program's colours under a contrast theme.
 *
 * READABLE: the selftest checks that the text colour and every bright
 * colour (what the prompt uses) have a contrast of at least 3:1 against
 * the background, the WCAG measure (scheme_contrast below).
 */
#include "kovalen.h"
#include "terminal.h"
#include "kui/kui.h"

const struct scheme schemes[SCHEME_COUNT] = {
    {
        .id = "pantheon", .name = "Pantheon",
        .colors = { 0x2C2C2C, 0xED5353, 0x68B723, 0xF9C440, 0x3689E6, 0xA56DE2, 0x28BCA3, 0xCCCCCC,
                    0x7E8087, 0xFF8C82, 0x9BDB4D, 0xFFE16B, 0x64BAFF, 0xCD9EF7, 0x6BE4D0, 0xFAFAFA },
        .foreground = 0xE6E6E6, .background = 0x1E1E1E, .cursor = 0xE6E6E6,
        .selection = 0x2D5C91, .match = 0x6B5A1E, .match_current = 0xB8860B,
    },
    {
        .id = "campbell", .name = "Campbell",
        .colors = { 0x0C0C0C, 0xC50F1F, 0x13A10E, 0xC19C00, 0x0037DA, 0x881798, 0x3A96DD, 0xCCCCCC,
                    0x767676, 0xE74856, 0x16C60C, 0xF9F1A5, 0x3B78FF, 0xB4009E, 0x61D6D6, 0xF2F2F2 },
        .foreground = 0xCCCCCC, .background = 0x0C0C0C, .cursor = 0xCCCCCC,
        .selection = 0x264F78, .match = 0x5C4A10, .match_current = 0xA67C00,
    },
    {
        .id = "one-half-dark", .name = "One Half Dark",
        .colors = { 0x282C34, 0xE06C75, 0x98C379, 0xE5C07B, 0x61AFEF, 0xC678DD, 0x56B6C2, 0xDCDFE4,
                    0x5A6374, 0xE06C75, 0x98C379, 0xE5C07B, 0x61AFEF, 0xC678DD, 0x56B6C2, 0xDCDFE4 },
        .foreground = 0xDCDFE4, .background = 0x282C34, .cursor = 0xA3B3CC,
        .selection = 0x3E4F6B, .match = 0x6B5A2E, .match_current = 0xB0883A,
    },
    {
        .id = "solarized-dark", .name = "Solarized Dark",
        .colors = { 0x073642, 0xDC322F, 0x859900, 0xB58900, 0x268BD2, 0xD33682, 0x2AA198, 0xEEE8D5,
                    0x657B83, 0xF0625F, 0xA6BD1F, 0xD9AA2E, 0x55A8EB, 0xE8679F, 0x4CC4BA, 0xFDF6E3 },
        .foreground = 0x93A1A1, .background = 0x002B36, .cursor = 0x93A1A1,
        .selection = 0x1B4B5A, .match = 0x544A0E, .match_current = 0x9A7E00,
    },
};

int scheme_index(const char *id)
{
    for (int i = 0; i < SCHEME_COUNT; i++)
        if (id != NULL && strcmp(schemes[i].id, id) == 0)
            return i;
    return -1;
}

const struct scheme *scheme_find(const char *id)
{
    int i = scheme_index(id);
    return &schemes[i < 0 ? 0 : i];
}

/* The relative luminance of a colour, times 10000 (WCAG 2): each channel
 * made linear (sRGB's curve; a small table-free approximation: x^2.2 by
 * x * x * (0.8 + 0.2 x) is within a few per cent, plenty for 3:1). */
static uint32_t luminance(uint32_t rgb)
{
    float channel[3] = { (float)((rgb >> 16) & 0xFF) / 255.0f,
                         (float)((rgb >> 8) & 0xFF) / 255.0f,
                         (float)(rgb & 0xFF) / 255.0f };
    for (int i = 0; i < 3; i++) {
        float x = channel[i];
        channel[i] = x * x * (0.8f + 0.2f * x);
    }
    float l = 0.2126f * channel[0] + 0.7152f * channel[1] + 0.0722f * channel[2];
    return (uint32_t)(l * 10000.0f);
}

uint32_t scheme_contrast(uint32_t a, uint32_t b)
{
    uint32_t la = luminance(a), lb = luminance(b);
    uint32_t hi = la > lb ? la : lb, lo = la > lb ? lb : la;
    /* (L1 + 0.05) / (L2 + 0.05), times 100 */
    return (hi + 500) * 100 / (lo + 500);
}

void scheme_for_contrast(const struct scheme *base, const struct kui_theme *theme,
                         struct scheme *out)
{
    *out = *base;
    out->background = kui_theme_color(theme, KUI_C_WINDOW) & 0xFFFFFFu;
    out->foreground = kui_theme_color(theme, KUI_C_TEXT) & 0xFFFFFFu;
    out->cursor = out->foreground;
    out->selection = kui_theme_color(theme, KUI_C_TEXT_SELECTION) & 0xFFFFFFu;
    out->selection_text = 0xFF000000u | kui_theme_color(theme, KUI_C_ON_ACCENT);
    out->match = kui_theme_color(theme, KUI_C_HOVER) & 0xFFFFFFu;
    out->match_current = kui_theme_color(theme, KUI_C_FOCUS_RING) & 0xFFFFFFu;
}
