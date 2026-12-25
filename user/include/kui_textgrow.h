/*
 * kui_textgrow.h - a fixed width that grows with the person's text size
 * (K583).
 *
 * Many of the apps' controls have widths in points chosen at 100% text
 * (Settings > Accessibility > Text size): the reference pictures are
 * drawn with them, and at 100% they must stay exactly as they are. At
 * 125% or 150% the same words are wider and were cut ("Run new task"
 * without its end). kui_text_grown() gives the width plus what its
 * words grew by: the label measured in the theme's font at the window's
 * text size, less the same at 100% (that width times 100 / text size).
 * At 100% it is the fixed width, to the point; above, the room around
 * the words stays as designed.
 *
 * Header-only (kui's API 1.0 is frozen; this needs nothing but its
 * public calls).
 */
#ifndef KUI_TEXTGROW_H
#define KUI_TEXTGROW_H

#include "kui/kui.h"
#include "gfx/font.h"

static inline int32_t kui_text_grown(kui_ui *ui, enum kui_font_token f, const char *text,
                                     int32_t fixed)
{
    uint32_t size = kui_get_choices(ui)->text_size;
    if (size <= 100 || text == NULL)
        return fixed;
    const struct gfx_font *font = kui_theme_font(kui_get_theme(ui), f, 100);
    if (font == NULL)
        return fixed * (int32_t)size / 100;     /* no font to measure: in step */
    int32_t now = gfx_text_width(font, text);
    int32_t at100 = (int32_t)(((int64_t)now * 100 + size - 1) / size);
    return fixed + (now > at100 ? now - at100 : 0) + 1;
}

#endif
