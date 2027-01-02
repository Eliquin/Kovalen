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
static char try_text[72];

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

static void refused(int err, const char *what, uint32_t question)
{
    /* The kernel says which rule refused (K436; the layout has a rule of
     * its own since K770, `question`); its words, when it still refuses
     * for that reason. */
    struct input_explain why;
    const char *text = err == -EPERM || err == -EBUSY
                     ? input_refusal(question, err, &why) : NULL;
    if (text != NULL)
        app_toast(true, "The %s could not be changed: %s.", what, text);
    else if (err == -EPERM)
        app_toast(true, "Only the person logged in (or root) may change the %s.", what);
    else
        app_toast(true, "The %s could not be changed: %s.", what, error_name(err));
}

static void view(kui_ui *ui)
{
    int now = current_layout();

    part_heading(ui, "Keyboard layout");
    /* The person's alone (audit 17): another layout makes their next
     * password wrong at the lock screen. */
    part_card_open_flags(ui, "layouts", KUI_PERSON_ONLY);
    for (int i = 0; i < KEYBOARD_LAYOUT_COUNT; i++) {
        if (i > 0)
            part_line(ui);
        char code[INPUT_LAYOUT_NAME_MAX];
        snprintf(code, sizeof code, "%s", keyboard_layouts[i].name);
        for (char *c = code; *c != '\0'; c++)
            if (*c >= 'a' && *c <= 'z')
                *c = (char)(*c - 'a' + 'A');
        part_row_open(ui, keyboard_layouts[i].description, NULL);
        kui_text(ui, code, .key = kui_key("code"), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_radio(ui, "", .key = kui_key("ctl"), .name = keyboard_layouts[i].description,
                  .checked = i == now, .msg = PMC(ID_LAYOUT, i));
        part_close(ui);
    }
    part_close(ui);
    part_note(ui, "The layout is used at once, everywhere, and again each time you log in. "
                  "In the Terminal, 'keymap' switches it for the moment. Accent keys work as "
                  "in Windows: ^ then e types \xC3\xAA.");

    part_heading(ui, "Key repeat");
    part_card_open(ui, "repeat");
    uint32_t delay = have_config ? config.repeat_delay_ms : INPUT_REPEAT_DELAY_DEFAULT;
    uint32_t rate = have_config ? config.repeat_rate : INPUT_REPEAT_RATE_DEFAULT;
    char detail[64];
    snprintf(detail, sizeof detail, "How long a key is held before it repeats: %u ms", delay);
    part_choices(ui, "Delay until repeat", detail, ID_DELAY, delay_names,
                 PREFS_REPEAT_DELAY_CHOICE_COUNT,
                 choice_index(prefs_repeat_delay_choices, PREFS_REPEAT_DELAY_CHOICE_COUNT, delay),
                 have_config);
    part_line(ui);
    snprintf(detail, sizeof detail, "Then %u times a second", rate);
    part_choices(ui, "Repeat rate", detail, ID_RATE, rate_names, PREFS_REPEAT_RATE_CHOICE_COUNT,
                 choice_index(prefs_repeat_rate_choices, PREFS_REPEAT_RATE_CHOICE_COUNT, rate),
                 have_config);
    part_line(ui);
    part_row_open(ui, "Try it", NULL);
    kui_field(ui, try_text, .key = kui_key("ctl"), .name = "Try it",
              .placeholder = "Hold a key down here to try it", .msg = PM(ID_TRY),
              .max_length = sizeof try_text - 1, .width = KUI_FIXED(300));
    part_close(ui);
    part_close(ui);
    part_note(ui, "A PS/2 keyboard is told the new timing (it repeats keys itself); a USB "
                  "keyboard's keys are repeated by Kovalen with the same timing. Kept with "
                  "your settings, and set again each time you log in.");

    part_heading(ui, "Keyboard");
    char keys[32];
    uint32_t d = have_state ? state.devices : 0;
    format_count(have_state ? state.key_events : 0, keys, sizeof keys);
    const char *const labels[] = { "Connected keyboard", "Key presses since start-up" };
    const char *const values[] = { (d & INPUT_DEVICE_KEYBOARD) ? "Yes" : "None found", keys };
    part_table(ui, "keyboard", labels, values, 2);
    part_note(ui, "If a program that took the keyboard stops responding, Ctrl+Alt+Backspace "
                  "takes it back. The mouse has a page of its own.");
}

static void choose_layout(int value)
{
    int err = input_set_layout(keyboard_layouts[value].name);
    if (err < 0) {
        refused(err, "keyboard layout", INPUT_EXPLAIN_SET_LAYOUT);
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
        refused(err, "key repeat", INPUT_EXPLAIN_CONFIGURE);
        return;
    }
    config = want;
    if (app.desktop != NULL) {
        settings_set_int(app.desktop, "keyboard", "repeat_delay", delay);
        settings_set_int(app.desktop, "keyboard", "repeat_rate", rate);
        app_save_desktop();
    }
}

static void update(int id, int choice, const struct kui_msg *m)
{
    switch (id) {
    case ID_LAYOUT:
        if (app_refuse_agent(m, "the keyboard layout"))
            break;
        if (choice >= 0 && choice < KEYBOARD_LAYOUT_COUNT && choice != current_layout())
            choose_layout(choice);
        break;
    case ID_DELAY:
        if (choice >= 0 && choice < PREFS_REPEAT_DELAY_CHOICE_COUNT)
            set_repeat(prefs_repeat_delay_choices[choice], config.repeat_rate);
        break;
    case ID_RATE:
        if (choice >= 0 && choice < PREFS_REPEAT_RATE_CHOICE_COUNT)
            set_repeat(config.repeat_delay_ms, prefs_repeat_rate_choices[choice]);
        break;
    case ID_TRY: {
        /* a place to try the timing: kept, and emptied when full */
        size_t n = m->text_len < sizeof try_text - 1 ? m->text_len : sizeof try_text - 1;
        if (n >= sizeof try_text - 2)
            n = 0;
        memcpy(try_text, m->text, n);
        try_text[n] = '\0';
        break;
    }
    default:
        break;
    }
}

const struct page page_keyboard = {
    .name = "Keyboard",
    .key = "devices/keyboard",
    .aliases = "keyboard",
    .keywords = "Keyboard layout|Keymap=Keyboard layout|US=Keyboard layout|"
                "UK=Keyboard layout|German=Keyboard layout|French=Keyboard layout|"
                "Spanish=Keyboard layout|AZERTY=Keyboard layout|QWERTZ=Keyboard layout|"
                "Key repeat|Repeat rate|Delay until repeat|Typematic=Key repeat|"
                "Held key=Delay until repeat|Try it|Key presses since start-up|"
                "Ctrl+Alt+Backspace=Keyboard",
    .icon = ICON_KEYBOARD,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
};
