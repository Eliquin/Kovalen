/*
 * page_keyboard.c - Keyboard & Mouse: the layout, and what is connected.
 *
 * THE LAYOUT
 * The keyboard layout belongs to the kernel's input hub (src/input/
 * keymap.c) and is switched by the shell's `keymap` command - there is
 * no system call for it. So choosing one here runs `keymap de` in a
 * hidden shell (shell.c), exactly as typing it in the Terminal would,
 * and reads the layout back from SYS_INPUT_STATE to show what is really
 * in use. Like `keymap`, the choice lasts until LearnOS restarts (it
 * always starts with the US layout).
 *
 * THE DEVICES
 * SYS_INPUT_STATE also says which devices the kernel found (PS/2
 * keyboard, PS/2 mouse with or without a wheel, VMware's absolute
 * pointer) and counts the events since start-up.
 */
#include "settingsapp.h"

enum { ID_LAYOUT = 1 };

static const struct {
    const char *name;               /* as `keymap` knows it */
    const char *description;
} layouts[] = {
    { "us", "English (United States)" },
    { "uk", "English (United Kingdom)" },
    { "de", "German (QWERTZ)" },
    { "fr", "French (AZERTY)" },
    { "es", "Spanish (Spain)" },
};
#define LAYOUT_COUNT ((int)(sizeof layouts / sizeof layouts[0]))

static struct input_state state;
static bool have_state;
static int switching = -1;          /* the layout being switched to, or -1 */

static void read_state(void)
{
    have_state = input_state(&state) == 0;
    if (have_state)
        state.layout[INPUT_LAYOUT_NAME_MAX - 1] = '\0';
}

static void enter(void)
{
    read_state();
}

static bool tick(void)
{
    read_state();                   /* the counts go up as you type */
    return true;
}

static int current_layout(void)
{
    if (!have_state)
        return -1;
    for (int i = 0; i < LAYOUT_COUNT; i++)
        if (strcmp(state.layout, layouts[i].name) == 0)
            return i;
    return -1;
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    int now = current_layout();

    y = draw_heading(s, x, y, w, "Keyboard layout");
    struct gfx_rect card = gfx_rect_make(x, y, w, LAYOUT_COUNT * ROW_H);
    draw_card(s, card);
    for (int i = 0; i < LAYOUT_COUNT; i++) {
        struct gfx_rect row = gfx_rect_make(x, y + i * ROW_H, w, ROW_H);
        if (i > 0)
            draw_separator(s, x + 14, row.y, w - 28);
        bool busy = shell_busy();
        if (control_hovered(ID_LAYOUT, i) && !busy)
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
        snprintf(code, sizeof code, "%s", layouts[i].name);
        for (char *p = code; *p != '\0'; p++)
            *p = (char)(*p - 'a' + 'A');
        draw_row(s, gfx_rect_make(row.x + 26, row.y, row.w - 26, row.h), layouts[i].description,
                 NULL, i == switching ? "Switching..." : code);
        if (control_focused(ID_LAYOUT, i) && controls.focus_visible)
            draw_focus_ring(s, gfx_rect_inset(row, -3), 6);
        control_add(row, ID_LAYOUT, i, CONTROL_CHOICE, !busy);
    }
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  "The layout is used at once, everywhere. LearnOS starts with the US layout "
                  "each time; in the Terminal, 'keymap' does the same. Accent keys work as in "
                  "Windows: ^ then e types \xC3\xAA.") + 22;

    y = draw_heading(s, x, y, w, "Devices");
    char keyboard[64], mouse[96], keys[32], moves[32], lost[32];
    uint32_t d = have_state ? state.devices : 0;
    snprintf(keyboard, sizeof keyboard, "%s",
             (d & INPUT_DEVICE_KEYBOARD) ? "PS/2 keyboard" : "none found");
    if (d & INPUT_DEVICE_ABSOLUTE)
        snprintf(mouse, sizeof mouse, "VMware absolute pointer%s",
                 (d & INPUT_DEVICE_WHEEL) ? ", with a wheel" : "");
    else if (d & INPUT_DEVICE_MOUSE)
        snprintf(mouse, sizeof mouse, "PS/2 mouse, %s",
                 (d & INPUT_DEVICE_5BUTTONS) ? "wheel and 5 buttons"
                 : (d & INPUT_DEVICE_WHEEL) ? "wheel and 3 buttons" : "3 buttons");
    else
        strlcpy(mouse, "none found", sizeof mouse);
    snprintf(keys, sizeof keys, "%u", have_state ? (unsigned)state.key_events : 0);
    snprintf(moves, sizeof moves, "%u", have_state ? (unsigned)state.pointer_events : 0);
    snprintf(lost, sizeof lost, "%u", have_state ? (unsigned)state.dropped_events : 0);
    const char *labels[] = { "Keyboard", "Pointer", "Key presses since start-up",
                             "Pointer events since start-up", "Events lost (a slow program)" };
    const char *values[] = { keyboard, mouse, keys, moves, lost };
    int rows = 5;
    card = gfx_rect_make(x, y, w, rows * ROW_H);
    draw_card(s, card);
    for (int i = 0; i < rows; i++) {
        if (i > 0)
            draw_separator(s, x + 14, y + i * ROW_H, w - 28);
        draw_row(s, gfx_rect_make(x, y + i * ROW_H, w, ROW_H), labels[i], NULL, values[i]);
    }
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  "With VMware's pointer the mouse moves in and out of the virtual machine's "
                  "window freely. If a program that took the keyboard stops responding, "
                  "Ctrl+Alt+Backspace takes it back.");
    return y - area.y;
}

static void switched(bool finished, const char *answer)
{
    int wanted = switching;
    switching = -1;
    read_state();
    if (wanted >= 0 && current_layout() == wanted)
        app_toast(false, "Keyboard layout: %s", layouts[wanted].description);
    else
        app_toast(true, "%s", finished && answer[0] != '\0' ? answer
                                                            : "The layout could not be changed.");
    app_redraw();
}

static void activate(int id, int value)
{
    if (id != ID_LAYOUT || value < 0 || value >= LAYOUT_COUNT || value == current_layout())
        return;
    char command[32];
    snprintf(command, sizeof command, "keymap %s", layouts[value].name);
    int err = shell_run(command, NULL, NULL, NULL, switched);
    if (err < 0) {
        app_toast(true, "A shell could not be started: %s.", error_name(err));
        return;
    }
    switching = value;
    app_redraw();
}

const struct page page_keyboard = {
    .name = "Keyboard & Mouse",
    .keywords = "Keyboard layout|Keymap|US|UK|German|French|Spanish|Mouse|Pointer|"
                "Ctrl+Alt+Backspace",
    .icon = ICON_KEYBOARD,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
};
