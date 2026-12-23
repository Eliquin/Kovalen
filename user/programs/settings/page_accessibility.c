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

static void view(kui_ui *ui)
{
    struct system_prefs p;
    app_system_prefs(&p);

    part_heading(ui, "Text");
    part_card_open(ui, "text");
    static const char *const sizes[SYSTEM_TEXT_SIZE_CHOICE_COUNT] = { "100%", "125%", "150%" };
    int chosen = 0;
    for (int i = 0; i < SYSTEM_TEXT_SIZE_CHOICE_COUNT; i++)
        if (system_text_size_choices[i] == p.text_size)
            chosen = i;
    part_choices(ui, "Text size", "Larger text; the rest of a window keeps its size",
                 ID_TEXT_SIZE, sizes, SYSTEM_TEXT_SIZE_CHOICE_COUNT, chosen, true);
    part_close(ui);

    part_heading(ui, "Seeing what happens");
    part_card_open(ui, "motion");
    part_switch(ui, "Reduce motion", "Changes happen at once, without animation",
                ID_REDUCE_MOTION, p.reduce_motion, true);
    part_line(ui);
    part_switch(ui, "Always show the focus",
                "The ring round what typing goes to stays after a click too", ID_FOCUS_ALWAYS,
                p.focus_always, true);
    part_close(ui);
    part_note(ui, "Windows made with Kovalen UI change at once. The apps not yet moved to it "
                  "follow when they are.");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    struct system_prefs p;
    app_system_prefs(&p);
    struct system_prefs was = p;
    switch (id) {
    case ID_TEXT_SIZE:
        if (choice >= 0 && choice < SYSTEM_TEXT_SIZE_CHOICE_COUNT)
            p.text_size = (uint16_t)system_text_size_choices[choice];
        break;
    case ID_REDUCE_MOTION: p.reduce_motion = m->value != 0; break;
    case ID_FOCUS_ALWAYS:  p.focus_always = m->value != 0; break;
    default:
        return;
    }
    if (memcmp(&p, &was, sizeof p) != 0)
        app_save_system(&p);
}

const struct page page_accessibility = {
    .name = "Accessibility",
    .key = "accessibility",
    .keywords = "Text size|Bigger text=Text size|Font size=Text size|Larger=Text size|"
                "Reduce motion|Animations=Reduce motion|Motion=Reduce motion|"
                "Always show the focus|Focus ring=Always show the focus|"
                "Keyboard focus=Always show the focus",
    .icon = ICON_ACCESSIBILITY,
    .view = view,
    .update = update,
};
