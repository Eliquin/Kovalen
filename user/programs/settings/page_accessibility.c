/*
 * page_accessibility.c - Accessibility: what helps a person use the
 * screen (K481).
 *
 * Three system-wide choices of the "system" domain (system_prefs.h,
 * res/defaults/system.conf):
 *   Text size         100 %, 125 % or 150 %: the text alone grows (the
 *                     fonts are bitmaps, so it comes in steps), the rest
 *                     of a window stays its size
 *   Reduce motion     no animations
 *   Always show focus the focus ring stays after a click too, not only
 *                     after a key, so a person always sees where typing
 *                     goes
 * The desktop reads them again every two seconds and tells every window;
 * windows made with Kovalen UI (kui) follow at once, the others when they
 * move to it (PLAN.md K483). Only settings that something follows are
 * shown: the reserved names in system_prefs.h (a screen reader, sticky
 * keys, more contrast) come with the work that makes them do something.
 */
#include "settingsapp.h"

enum { ID_TEXT_SIZE = 1, ID_REDUCE_MOTION, ID_FOCUS_ALWAYS };

static void enter(void)
{
}

static void switch_row(struct gfx_surface *s, struct gfx_rect row, const char *label,
                       const char *detail, int id, bool on)
{
    draw_row(s, gfx_rect_make(row.x, row.y, row.w - 60, row.h), label, detail, NULL);
    anchor_add(label, row);
    ui_switch(s, row.x + row.w - CARD_PAD, row.y + row.h / 2, id, on, true);
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    struct system_prefs p;
    app_system_prefs(&p);

    y = draw_heading(s, x, y, w, "Text");
    struct gfx_rect card = gfx_rect_make(x, y, w, ROW_H + 8);
    draw_card(s, card);
    static const char *const sizes[SYSTEM_TEXT_SIZE_CHOICE_COUNT] = { "100%", "125%", "150%" };
    int chosen = 0;
    for (int i = 0; i < SYSTEM_TEXT_SIZE_CHOICE_COUNT; i++)
        if (system_text_size_choices[i] == p.text_size)
            chosen = i;
    struct gfx_rect row = gfx_rect_make(x, y + 4, w, ROW_H);
    draw_row(s, gfx_rect_make(row.x, row.y, w - 240, row.h), "Text size",
             "Larger text; the rest of a window keeps its size", NULL);
    ui_segmented(s, x + w - CARD_PAD, row.y + row.h / 2, ID_TEXT_SIZE, sizes,
                 SYSTEM_TEXT_SIZE_CHOICE_COUNT, chosen, true);
    y += card.h + 12;

    y = draw_heading(s, x, y, w, "Seeing what happens");
    card = gfx_rect_make(x, y, w, 2 * ROW_H + 8);
    draw_card(s, card);
    row = gfx_rect_make(x, y + 4, w, ROW_H);
    switch_row(s, row, "Reduce motion", "Changes happen at once, without animation",
               ID_REDUCE_MOTION, p.reduce_motion);
    row.y += ROW_H;
    draw_separator(s, x + 16, row.y, w - 32);
    switch_row(s, row, "Always show the focus", "The ring round what typing goes to stays "
               "after a click too", ID_FOCUS_ALWAYS, p.focus_always);
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  "Windows made with Kovalen UI change at once. The apps not yet moved to it "
                  "follow when they are.");
    return y - area.y;
}

static void activate(int id, int value)
{
    struct system_prefs p;
    app_system_prefs(&p);
    struct system_prefs was = p;
    switch (id) {
    case ID_TEXT_SIZE:
        if (value >= 0 && value < SYSTEM_TEXT_SIZE_CHOICE_COUNT)
            p.text_size = (uint16_t)system_text_size_choices[value];
        break;
    case ID_REDUCE_MOTION: p.reduce_motion = !p.reduce_motion; break;
    case ID_FOCUS_ALWAYS:  p.focus_always = !p.focus_always; break;
    default:
        return;
    }
    if (memcmp(&p, &was, sizeof p) != 0)
        app_save_system(&p);
    app_redraw();
}

const struct page page_accessibility = {
    .name = "Accessibility",
    .key = "accessibility",
    .keywords = "Text size|Bigger text=Text size|Font size=Text size|Larger=Text size|"
                "Reduce motion|Animations=Reduce motion|Motion=Reduce motion|"
                "Always show the focus|Focus ring=Always show the focus|"
                "Keyboard focus=Always show the focus",
    .icon = ICON_ACCESSIBILITY,
    .enter = enter,
    .draw = draw,
    .activate = activate,
};
