/*
 * colors.c - colour conversions and the palette.
 *
 * Paint's colours are ordinary 0xFFRRGGBB numbers (opaque, see paint.h).
 * The Edit colours dialog also shows them two other ways:
 *
 *   HSV - hue (which colour of the rainbow, 0-360 degrees round the
 *         colour wheel), saturation (0 = grey, 1 = pure colour) and value
 *         (0 = black, 1 = as bright as it gets). It is how people think
 *         about colour - "a darker, less vivid blue" - so the dialog's
 *         big square picks saturation and value, the bar beside it hue.
 *   hex - "#RRGGBB", as web pages and other programs write colours.
 *
 * RGB -> HSV -> RGB comes back to exactly the same colour (the self-test
 * checks every 7th colour of the 16.7 million), because both directions
 * round to the nearest whole value.
 */
#include "paint.h"

/* The 20 colours of the palette: a row of strong colours, a row of light
 * ones, each starting with black / white. Kovalen's own choice. */
const uint32_t palette[PALETTE_COUNT] = {
    0xFF000000, 0xFF4A4A4A, 0xFF8C1C1C, 0xFFE53935, 0xFFF57C00,
    0xFFFDD835, 0xFF2E9E4B, 0xFF1E88E5, 0xFF283593, 0xFF8E24AA,
    0xFFFFFFFF, 0xFFB0B0B0, 0xFF8D6E63, 0xFFF48FB1, 0xFFFFB74D,
    0xFFFFF59D, 0xFFAED581, 0xFF81D4FA, 0xFF7986CB, 0xFFCE93D8,
};

struct hsv color_to_hsv(uint32_t rgb)
{
    float r = (float)((rgb >> 16) & 0xFF) / 255.0f;
    float g = (float)((rgb >> 8) & 0xFF) / 255.0f;
    float b = (float)(rgb & 0xFF) / 255.0f;
    float max = r > g ? (r > b ? r : b) : (g > b ? g : b);
    float min = r < g ? (r < b ? r : b) : (g < b ? g : b);
    float d = max - min;
    struct hsv out = { 0.0f, max > 0.0f ? d / max : 0.0f, max };
    if (d > 0.0f) {
        if (max == r)
            out.h = 60.0f * ((g - b) / d);
        else if (max == g)
            out.h = 60.0f * ((b - r) / d + 2.0f);
        else
            out.h = 60.0f * ((r - g) / d + 4.0f);
        if (out.h < 0.0f)
            out.h += 360.0f;
    }
    return out;
}

static uint32_t channel(float c)
{
    if (c <= 0.0f)
        return 0;
    if (c >= 1.0f)
        return 255;
    return (uint32_t)(c * 255.0f + 0.5f);
}

uint32_t color_from_hsv(struct hsv c)
{
    float h = c.h, s = c.s, v = c.v;
    if (s < 0.0f) s = 0.0f;
    if (s > 1.0f) s = 1.0f;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    while (h < 0.0f)
        h += 360.0f;
    while (h >= 360.0f)
        h -= 360.0f;
    /* The wheel has six 60-degree sectors; in each, one channel is at the
     * top (v), one at the bottom (v(1 - s)) and one in between. */
    float sector = h / 60.0f;
    int i = (int)sector;
    float f = sector - (float)i;
    float p = v * (1.0f - s), q = v * (1.0f - s * f), t = v * (1.0f - s * (1.0f - f));
    float r, g, b;
    switch (i) {
    case 0:  r = v; g = t; b = p; break;
    case 1:  r = q; g = v; b = p; break;
    case 2:  r = p; g = v; b = t; break;
    case 3:  r = p; g = q; b = v; break;
    case 4:  r = t; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
    }
    return gfx_rgb(channel(r), channel(g), channel(b));
}

void color_to_hex(uint32_t rgb, char out[8])
{
    static const char digits[] = "0123456789ABCDEF";
    out[0] = '#';
    for (int i = 0; i < 6; i++)
        out[1 + i] = digits[(rgb >> (20 - 4 * i)) & 0xF];
    out[7] = '\0';
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool color_from_hex(const char *text, uint32_t *rgb)
{
    while (*text == ' ')
        text++;
    if (*text == '#')
        text++;
    size_t n = strlen(text);
    while (n > 0 && text[n - 1] == ' ')
        n--;
    if (n != 6 && n != 3)
        return false;
    uint32_t value = 0;
    for (size_t i = 0; i < n; i++) {
        int d = hex_digit(text[i]);
        if (d < 0)
            return false;
        /* "#abc" is short for "#aabbcc". */
        value = n == 3 ? value << 8 | (uint32_t)d << 4 | (uint32_t)d : value << 4 | (uint32_t)d;
    }
    *rgb = 0xFF000000u | value;
    return true;
}
