/*
 * page_keyboard.c - Keyboard: the layout, how held keys repeat, and the
 * keyboard itself.
 *
 * THE LAYOUT
 * The keyboard layout belongs to the kernel's input hub (src/input/
 * keymap.c). Choosing one here switches it at once (SYS_INPUT_CONFIG's
 * INPUT_CONFIG_SET_LAYOUT, what the shell's `keymap` does too) and keeps
 * the choice in the desktop's settings ([keyboard] layout in
 * desktop.conf): the desktop sets it again after each login, so it is no
 * longer lost at a restart. The rows show the layout the hub really uses
 * (SYS_INPUT_STATE), so a `keymap` typed in a Terminal shows here too.
 *
 * KEY REPEAT
 * How long a key is held before it repeats, and how fast it then repeats
 * ([keyboard] repeat_delay, repeat_rate; desktop_prefs.h). The kernel
 * tells a PS/2 keyboard (it repeats keys itself: the "typematic" command)
 * and repeats a USB keyboard's keys itself with the same timing
 * (SYS_INPUT_CONFIG). Like the mouse: now, and again at each login. A
 * field under the choices lets you try it.
 *
 * THE KEYBOARD
 * SYS_INPUT_STATE also says whether the kernel found a keyboard and
 * counts the key presses since start-up.
 *
 * Who may change them: root and the person logged in (the kernel answers
 * -EPERM to anyone else; the page says so).
 */
#include "settingsapp.h"
#include "desktop_prefs.h"
#include "keyboard_layouts.h"

enum { ID_LAYOUT = 1, ID_DELAY, ID_RATE, ID_TRY };


static const char *const delay_names[PREFS_REPEAT_DELAY_CHOICE_COUNT] = {
    "Short", "Medium", "Long", "Longest" };
static const char *const rate_names[PREFS_REPEAT_RATE_CHOICE_COUNT] = {
    "Slow", "Normal", "Fast" };

static struct input_state state;
static bool have_state;
static struct input_config config;
static bool have_config;
static char try_text[FIELD_MAX];
static struct look_edit try_field = LOOK_EDIT_ON(try_text);

static void read_state(void)
{
    have_state = input_state(&state) == 0;
    if (have_state)
        state.layout[INPUT_LAYOUT_NAME_MAX - 1] = '\0';
    have_config = input_config_get(&config) == 0;
}

static void enter(void)
{
    read_state();
}

/* The key count goes up as you type: redraw only when it moved. */
static bool tick(void)
{
    struct input_state before = state;
    struct input_config c = config;
    bool had = have_state;
    read_state();
    return had != have_state || before.key_events != state.key_events ||
           strcmp(before.layout, state.layout) != 0 || before.devices != state.devices ||
           c.repeat_delay_ms != config.repeat_delay_ms || c.repeat_rate != config.repeat_rate;
}

static int current_layout(void)
{
    if (!have_state)
        return -1;
    for (int i = 0; i < KEYBOARD_LAYOUT_COUNT; i++)
        if (strcmp(state.layout, keyboard_layouts[i].name) == 0)
            return i;
    return -1;
}

static void refused(int err, const char *what)
{
    /* The kernel says which rule refused (K436); its words, when it
     * still refuses for that reason. */
    struct input_explain why;
    const char *text = err == -EPERM || err == -EBUSY
                     ? input_refusal(INPUT_EXPLAIN_CONFIGURE, err, &why) : NULL;
    if (text != NULL)
        app_toast(true, "The %s could not be changed: %s.", what, text);
    else if (err == -EPERM)
        app_toast(true, "Only the person logged in (or root) may change the %s.", what);
    else
        app_toast(true, "The %s could not be changed: %s.", what, error_name(err));
}

/* A row with a label, a detail and a segmented control at the right. */
static void choice_row(struct gfx_surface *s, struct gfx_rect row, const char *label,
                       const char *detail, int id, const char *const *names, int count,
                       int selected)
{
    int32_t sw = segmented_width(names, count);
    draw_row(s, gfx_rect_make(row.x, row.y, row.w - sw - 24, row.h), label, detail, NULL);
    anchor_add(label, row);
    ui_segmented(s, row.x + row.w - CARD_PAD, row.y + row.h / 2, id, names, count, selected,
                 have_config);
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    int now = current_layout();

    y = draw_heading(s, x, y, w, "Keyboard layout");
    struct gfx_rect card = gfx_rect_make(x, y, w, KEYBOARD_LAYOUT_COUNT * ROW_H);
    draw_card(s, card);
    anchor_add("Keyboard layout", card);
    for (int i = 0; i < KEYBOARD_LAYOUT_COUNT; i++) {
        struct gfx_rect row = gfx_rect_make(x, y + i * ROW_H, w, ROW_H);
        if (i > 0)
            draw_separator(s, x + CARD_PAD, row.y, w - 2 * CARD_PAD);
        if (control_hovered(ID_LAYOUT, i))
            gfx_fill_round_rect(s, gfx_rect_inset(row, -3), 6, COLOR_HOVER);
        /* A radio dot on the left, filled for the layout in use. */
        float cx = (float)(row.x + 24), cy = (float)(row.y + ROW_H / 2);
        if (i == now) {
            gfx_fill_circle(s, cx, cy, 8.0f, COLOR_ACCENT);
            gfx_fill_circle(s, cx, cy, 3.0f, gfx_rgb(0xFF, 0xFF, 0xFF));
        } else {
            gfx_draw_circle(s, cx, cy, 7.5f, 1.5f, gfx_rgba(0xA0, 0xA0, 0xA0, 0xC0));
        }
        char code[8];
        snprintf(code, sizeof code, "%s", keyboard_layouts[i].name);
        for (char *p = code; *p != '\0'; p++)
            *p = (char)(*p - 'a' + 'A');
        draw_row(s, gfx_rect_make(row.x + 26, row.y, row.w - 26, row.h),
                 keyboard_layouts[i].description, NULL, code);
        if (control_focused(ID_LAYOUT, i) && controls.focus_visible)
            draw_focus_ring(s, gfx_rect_inset(row, -3), 6);
        control_add(row, ID_LAYOUT, i, CONTROL_CHOICE, true);
    }
    y += card.h + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  "The layout is used at once, everywhere, and again each time you log in. "
                  "In the Terminal, 'keymap' switches it for the moment. Accent keys work as "
                  "in Windows: ^ then e types \xC3\xAA.") + GAP_SECTION;

    y = draw_heading(s, x, y, w, "Key repeat");
    card = gfx_rect_make(x, y, w, 2 * 56 + 60);
    draw_card(s, card);
    uint32_t delay = have_config ? config.repeat_delay_ms : INPUT_REPEAT_DELAY_DEFAULT;
    uint32_t rate = have_config ? config.repeat_rate : INPUT_REPEAT_RATE_DEFAULT;
    char detail[64];
    snprintf(detail, sizeof detail, "How long a key is held before it repeats: %u ms", delay);
    choice_row(s, gfx_rect_make(x, y, w, 56), "Delay until repeat", detail, ID_DELAY,
               delay_names, PREFS_REPEAT_DELAY_CHOICE_COUNT,
               choice_index(prefs_repeat_delay_choices, PREFS_REPEAT_DELAY_CHOICE_COUNT, delay));
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    snprintf(detail, sizeof detail, "Then %u times a second", rate);
    choice_row(s, gfx_rect_make(x, y, w, 56), "Repeat rate", detail, ID_RATE, rate_names,
               PREFS_REPEAT_RATE_CHOICE_COUNT,
               choice_index(prefs_repeat_rate_choices, PREFS_REPEAT_RATE_CHOICE_COUNT, rate));
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    anchor_add("Try it", gfx_rect_make(x, y, w, 60));
    ui_field(s, gfx_rect_make(x + CARD_PAD, y + 14, w - 2 * CARD_PAD, 32), ID_TRY, &try_field,
             "Hold a key down here to try it", true);
    y = card.y + card.h + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  "A PS/2 keyboard is told the new timing (it repeats keys itself); a USB "
                  "keyboard's keys are repeated by Kovalen with the same timing. Kept with "
                  "your settings, and set again each time you log in.") + GAP_SECTION;

    y = draw_heading(s, x, y, w, "Keyboard");
    char keyboard[64], keys[32];
    uint32_t d = have_state ? state.devices : 0;
    snprintf(keyboard, sizeof keyboard, "%s",
             (d & INPUT_DEVICE_KEYBOARD) ? "PS/2 keyboard" : "none found");
    format_count(have_state ? state.key_events : 0, keys, sizeof keys);
    const char *labels[] = { "Connected keyboard", "Key presses since start-up" };
    const char *values[] = { keyboard, keys };
    y = draw_table(s, x, y, w, labels, values, 2);
    y = draw_note(s, x, y, w,
                  "If a program that took the keyboard stops responding, Ctrl+Alt+Backspace "
                  "takes it back. The mouse has a page of its own.");
    return y - area.y;
}

static void choose_layout(int value)
{
    int err = input_set_layout(keyboard_layouts[value].name);
    if (err < 0) {
        refused(err, "keyboard layout");
        return;
    }
    if (app.desktop != NULL) {
        settings_set_string(app.desktop, "keyboard", "layout", keyboard_layouts[value].name);
        app_save_desktop();
    }
    read_state();
    app_toast(false, "Keyboard layout: %s", keyboard_layouts[value].description);
}

static void set_repeat(uint32_t delay, uint32_t rate)
{
    if (!have_config)
        return;
    struct input_config want = config;
    want.repeat_delay_ms = (uint16_t)delay;
    want.repeat_rate = (uint16_t)rate;
    int err = input_config_set(&want);
    if (err < 0) {
        refused(err, "key repeat");
        return;
    }
    config = want;
    if (app.desktop != NULL) {
        settings_set_int(app.desktop, "keyboard", "repeat_delay", delay);
        settings_set_int(app.desktop, "keyboard", "repeat_rate", rate);
        app_save_desktop();
    }
}

static bool key(const struct input_event *e)
{
    if (controls.focus_id != ID_TRY || e->action == KEY_ACTION_RELEASE)
        return false;
    if (try_field.length + 2 >= FIELD_MAX)
        field_clear(&try_field);        /* full: start again */
    return field_key(&try_field, e);
}

static void activate(int id, int value)
{
    switch (id) {
    case ID_LAYOUT:
        if (value >= 0 && value < KEYBOARD_LAYOUT_COUNT && value != current_layout())
            choose_layout(value);
        break;
    case ID_DELAY:
        if (value >= 0 && value < PREFS_REPEAT_DELAY_CHOICE_COUNT)
            set_repeat(prefs_repeat_delay_choices[value], config.repeat_rate);
        break;
    case ID_RATE:
        if (value >= 0 && value < PREFS_REPEAT_RATE_CHOICE_COUNT)
            set_repeat(config.repeat_delay_ms, prefs_repeat_rate_choices[value]);
        break;
    default:
        return;
    }
    app_redraw();
}

const struct page page_keyboard = {
    .name = "Keyboard",
    .key = "keyboard",
    .keywords = "Keyboard layout|Keymap=Keyboard layout|US=Keyboard layout|"
                "UK=Keyboard layout|German=Keyboard layout|French=Keyboard layout|"
                "Spanish=Keyboard layout|AZERTY=Keyboard layout|QWERTZ=Keyboard layout|"
                "Key repeat|Repeat rate|Delay until repeat|Typematic=Key repeat|"
                "Held key=Delay until repeat|Try it|Key presses since start-up|"
                "Ctrl+Alt+Backspace=Keyboard",
    .icon = ICON_KEYBOARD,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key,
    .tick = tick,
};
