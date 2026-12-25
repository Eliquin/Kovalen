/*
 * page_accessibility.c - Accessibility: what helps a person use the
 * screen (K481).
 *
 * Four system-wide choices of the "system" domain (system_prefs.h,
 * res/defaults/system.conf):
 *   High contrast     every window and the desktop in "High contrast
 *                     black" (TK9; res/themes/high-contrast.theme): black,
 *                     white text, cyan selection, a yellow focus ring
 *                     that always shows, green for what is disabled;
 *                     apps' own colours give way (docs/TOOLKIT.md 1.5)
 *   Text size         100 %, 125 % or 150 %: the text alone grows (the
 *                     fonts are bitmaps, so it comes in steps), the rest
 *                     of a window stays its size
 *   Reduce motion     no animations
 *   Always show focus the focus ring stays after a click too, not only
 *                     after a key, so a person always sees where typing
 *                     goes
 * The desktop reads them again every two seconds and tells every window;
 * every app is made with Kovalen UI (kui) and follows at once. Only
 * settings that something follows are shown: the reserved names in
 * system_prefs.h (a screen reader, sticky keys) come with the work that
 * makes them do something.
 *
 * Typing has the Virtual Keyboard's launcher (user/programs/vkeyboard):
 * it asks the desktop to start it (WM_KEYBOARD_START; the desktop starts
 * the one keyboard it listens to, or shows the running one). The keyboard
 * keeps its own settings (number pad, dock, hover to type) in its Options.
 *
 * The High contrast card is person-only (KUI_PERSON_ONLY, docs/AI.md
 * 3.1; the owner, 23 December 2026): an agent that turned high contrast
 * off could leave someone unable to see what it does next. So is the
 * Typing card: the desktop starts the keyboard only right after the
 * person's own press in Settings (wm/protocol.h WM_KEYBOARD_START), and
 * an agent can't press "Open" for them either. The other choices stay
 * open to agents, as before.
 */
#include "settingsapp.h"

enum { ID_TEXT_SIZE = 1, ID_REDUCE_MOTION, ID_FOCUS_ALWAYS, ID_HIGH_CONTRAST, ID_KEYBOARD };

/* Why the keyboard didn't start, the last time "Open" was pressed (0:
 * it did, or not pressed yet). */
static int keyboard_error;

static void view(kui_ui *ui)
{
    struct system_prefs p;
    app_system_prefs(&p);

    part_heading(ui, "Contrast");
    part_card_open_flags(ui, "contrast", KUI_PERSON_ONLY);
    part_switch(ui, "High contrast",
                "Black, with white text, cyan for what is chosen and yellow for the focus "
                "and links. Every window and the desktop; apps' own colours give way",
                ID_HIGH_CONTRAST, p.high_contrast, true);
    part_close(ui);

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
    part_note(ui, "Every window changes at once; the desktop within two seconds.");

    part_heading(ui, "Typing");
    part_card_open_flags(ui, "typing", KUI_PERSON_ONLY);
    part_action(ui, "Virtual keyboard",
                "A keyboard on the screen: click or touch its keys, or rest the pointer on "
                "them, to type into the window you were using", "Open", ID_KEYBOARD, 0,
                PART_NORMAL, true);
    part_close(ui);
    if (keyboard_error != 0) {
        char text[96];
        snprintf(text, sizeof text, "The desktop couldn't be asked to start it: %s.",
                 error_name(keyboard_error));
        part_status(ui, text, DOT_WARNING);
    }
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
    case ID_HIGH_CONTRAST: p.high_contrast = m->value != 0; break;
    case ID_KEYBOARD: {
        int err = wm_keyboard_start(WM_KEYBOARD_AS_SAVED);
        keyboard_error = err < 0 ? err : 0;
        return;
    }
    default:
        return;
    }
    if (memcmp(&p, &was, sizeof p) != 0)
        app_save_system(&p);
}

const struct page page_accessibility = {
    .name = "Accessibility",
    .key = "accessibility",
    .keywords = "High contrast|Contrast=High contrast|Black theme=High contrast|"
                "Low vision=High contrast|"
                "Text size|Bigger text=Text size|Font size=Text size|Larger=Text size|"
                "Reduce motion|Animations=Reduce motion|Motion=Reduce motion|"
                "Always show the focus|Focus ring=Always show the focus|"
                "Keyboard focus=Always show the focus|"
                "Virtual keyboard|On-screen keyboard=Virtual keyboard|"
                "Onscreen keyboard=Virtual keyboard|Touch keyboard=Virtual keyboard",
    .icon = ICON_ACCESSIBILITY,
    .view = view,
    .update = update,
};
