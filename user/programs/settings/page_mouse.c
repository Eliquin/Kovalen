/*
 * page_mouse.c - Mouse & Touchpad: how the pointer moves and clicks.
 *
 * THREE SETTINGS, applied by the kernel's input hub (src/input/input.c,
 * SYS_INPUT_CONFIG in abi/input.h) to every event before any program
 * sees it:
 *   Pointer speed     a relative mouse's movements times 25 % ... 400 %
 *   Left-handed       the left and right buttons swapped
 *   Natural scrolling the wheel turns the page the other way
 *
 * The kernel keeps them only while it runs, so they are also written to
 * the desktop's settings ([mouse] in desktop.conf, desktop_prefs.h): the
 * desktop sets them again after each login, from the settings of whoever
 * logged in. Changing one here does both at once - the kernel now (you
 * feel it immediately), the settings for next time. Who may: root and
 * the person logged in (the kernel answers -EPERM to anyone else, and the
 * page says so).
 *
 * WHAT ISN'T HERE
 * A virtual machine's absolute pointer (VMware's, QEMU's USB tablet)
 * is wherever the pointer of the computer around it is; its speed is
 * set there, not here - the page says when that is the pointer in use. LearnOS has no touchpad driver
 * (a touchpad works as a PS/2 mouse), so there are no tap-to-click or
 * two-finger settings: they would do nothing.
 *
 * THE DEVICES
 * SYS_INPUT_STATE says which pointing devices the kernel found and
 * counts their events.
 */
#include "settingsapp.h"
#include "desktop_prefs.h"

enum { ID_SPEED = 1, ID_LEFT_HANDED, ID_NATURAL, ID_RESET };

#define SPEED_STEP     10           /* per cent, Left / Right              */
#define SAVE_EVERY_MS  300          /* while dragging                      */

static struct input_config config;
static bool have_config;
static struct input_state state;
static bool have_state;
static uint64_t last_save_ms;

static void read_all(void)
{
    have_config = input_config_get(&config) == 0;
    have_state = input_state(&state) == 0;
}

static void enter(void)
{
    read_all();
}

static bool tick(void)
{
    struct input_config c = config;
    struct input_state st = state;
    read_all();
    return c.pointer_speed != config.pointer_speed || c.flags != config.flags ||
           st.pointer_events != state.pointer_events || st.devices != state.devices;
}

/* Tell the kernel (now) and the settings (at most every SAVE_EVERY_MS
 * while dragging; at once when `save`). */
static void apply(struct input_config want, bool save)
{
    int err = input_config_set(&want);
    if (err < 0) {
        if (err == -EPERM)
            app_toast(true, "Only the person logged in (or root) may change the mouse.");
        else
            app_toast(true, "The mouse could not be changed: %s.", error_name(err));
        return;
    }
    config = want;
    have_config = true;
    if (app.desktop == NULL)
        return;
    settings_set_int(app.desktop, "mouse", "speed", want.pointer_speed);
    settings_set_bool(app.desktop, "mouse", "left_handed",
                      (want.flags & INPUT_CONFIG_LEFT_HANDED) != 0);
    settings_set_bool(app.desktop, "mouse", "natural_scroll",
                      (want.flags & INPUT_CONFIG_NATURAL_SCROLL) != 0);
    uint64_t now = uptime_ms();
    if (settings_dirty(app.desktop) && (save || now - last_save_ms >= SAVE_EVERY_MS)) {
        last_save_ms = now;
        app_save_desktop();
    }
}

static void set_speed(int32_t speed, bool save)
{
    if (speed < (int32_t)INPUT_SPEED_MIN)
        speed = INPUT_SPEED_MIN;
    if (speed > (int32_t)INPUT_SPEED_MAX)
        speed = INPUT_SPEED_MAX;
    struct input_config want = config;
    want.pointer_speed = (uint32_t)speed;
    apply(want, save);
}

static void slide(int id, uint32_t permille, bool done)
{
    if (id == ID_SPEED && have_config)
        set_speed((int32_t)speed_from_permille(permille), done);
}

static bool key(const struct input_event *e)
{
    if (!control_focused(ID_SPEED, 0) || !have_config || e->action == KEY_ACTION_RELEASE)
        return false;
    int32_t speed = (int32_t)config.pointer_speed;
    switch (e->key) {
    case KEY_LEFT:  speed -= SPEED_STEP; break;
    case KEY_RIGHT: speed += SPEED_STEP; break;
    case KEY_HOME:  speed = INPUT_SPEED_MIN; break;
    case KEY_END:   speed = INPUT_SPEED_MAX; break;
    default:        return false;
    }
    set_speed(speed, true);
    return true;
}

/* A switch row: label, detail, the switch at the right. */
static void switch_row(struct gfx_surface *s, struct gfx_rect row, const char *label,
                       const char *detail, int id, bool on)
{
    draw_row(s, gfx_rect_make(row.x, row.y, row.w - 60, row.h), label, detail, NULL);
    anchor_add(label, row);
    ui_switch(s, row.x + row.w - CARD_PAD, row.y + row.h / 2, id, on, have_config);
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    uint32_t d = have_state ? state.devices : 0;
    bool absolute = (d & INPUT_DEVICE_ABSOLUTE) != 0;

    y = draw_heading(s, x, y, w, "Pointer");
    int32_t rows_h = 64 + 2 * 56;
    struct gfx_rect card = gfx_rect_make(x, y, w, rows_h);
    draw_card(s, card);

    /* Pointer speed: Slow (tortoise end) ... Fast. */
    struct gfx_rect speed_row = gfx_rect_make(x, y, w, 64);
    anchor_add("Pointer speed", speed_row);
    gfx_draw_text(s, fonts.normal, x + CARD_PAD, y + 10, "Pointer speed", COLOR_TEXT);
    char value[16];
    snprintf(value, sizeof value, "%u %%", have_config ? config.pointer_speed : 100);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x + w - CARD_PAD - 80, y + 10, 80, 18),
                     value, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    int32_t label_w = 40;
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(x + CARD_PAD, y + 30, label_w, 28), "Slow",
                     GFX_ALIGN_LEFT, COLOR_TEXT_3);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(x + w - CARD_PAD - label_w, y + 30, label_w, 28),
                     "Fast", GFX_ALIGN_RIGHT, COLOR_TEXT_3);
    struct gfx_rect slider = gfx_rect_make(x + CARD_PAD + label_w + 6, y + 30,
                                           w - 2 * CARD_PAD - 2 * label_w - 12, 28);
    ui_slider(s, slider, ID_SPEED,
              permille_from_speed(have_config ? config.pointer_speed : INPUT_SPEED_DEFAULT),
              have_config);
    y += 64;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    bool left = have_config && (config.flags & INPUT_CONFIG_LEFT_HANDED);
    bool natural = have_config && (config.flags & INPUT_CONFIG_NATURAL_SCROLL);
    switch_row(s, gfx_rect_make(x, y, w, 56), "Left-handed",
               "Click with the right button, open menus with the left", ID_LEFT_HANDED, left);
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    switch_row(s, gfx_rect_make(x, y, w, 56), "Natural scrolling",
               "The page follows the wheel, as on a touch screen", ID_NATURAL, natural);
    y += 56 + GAP_AFTER_CARD;

    bool changed = have_config && (config.pointer_speed != INPUT_SPEED_DEFAULT ||
                                   config.flags != 0);
    int32_t bw = button_width("Restore Defaults");
    ui_button(s, gfx_rect_make(x, y, bw, LOOK_BUTTON_H), ID_RESET, 0, "Restore Defaults",
              BUTTON_NORMAL, changed);
    y += LOOK_BUTTON_H + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  absolute
                      ? "The pointer in use now is the virtual machine's absolute pointer: it "
                        "is wherever your own computer's pointer is, so its speed is set on "
                        "your computer. The buttons and the wheel follow the settings here."
                      : "Changes apply at once, to every program. They are kept with your "
                        "settings and set again each time you log in.") + GAP_SECTION;

    y = draw_heading(s, x, y, w, "Devices");
    char mouse[96], events[32], lost[32];
    if (absolute)
        snprintf(mouse, sizeof mouse, "Absolute pointer (virtual machine)%s",
                 (d & INPUT_DEVICE_WHEEL) ? ", with a wheel" : "");
    else if (d & INPUT_DEVICE_MOUSE)
        snprintf(mouse, sizeof mouse, "PS/2 mouse, %s",
                 (d & INPUT_DEVICE_5BUTTONS) ? "wheel and 5 buttons"
                 : (d & INPUT_DEVICE_WHEEL) ? "wheel and 3 buttons" : "3 buttons");
    else
        strlcpy(mouse, "none found", sizeof mouse);
    format_count(have_state ? state.pointer_events : 0, events, sizeof events);
    format_count(have_state ? state.dropped_events : 0, lost, sizeof lost);
    const char *labels[] = { "Pointing device", "Pointer events since start-up",
                             "Events lost (a slow program)", "Touchpad" };
    const char *values[] = { mouse, events, lost, "works as a mouse" };
    y = draw_table(s, x, y, w, labels, values, 4);
    y = draw_note(s, x, y, w,
                  "LearnOS has no touchpad driver: a laptop's touchpad works as a PS/2 mouse, "
                  "so tapping and two-finger gestures are not available.");
    return y - area.y;
}

static void activate(int id, int value)
{
    (void)value;
    if (!have_config)
        return;
    struct input_config want = config;
    switch (id) {
    case ID_LEFT_HANDED:
        want.flags ^= INPUT_CONFIG_LEFT_HANDED;
        break;
    case ID_NATURAL:
        want.flags ^= INPUT_CONFIG_NATURAL_SCROLL;
        break;
    case ID_RESET:
        want = prefs_input_config(INPUT_SPEED_DEFAULT, false, false);
        break;
    default:
        return;
    }
    apply(want, true);
    app_redraw();
}

const struct page page_mouse = {
    .name = "Mouse & Touchpad",
    .key = "mouse",
    .keywords = "Pointer speed|Speed=Pointer speed|Acceleration=Pointer speed|"
                "Left-handed|Swap buttons=Left-handed|Primary button=Left-handed|"
                "Natural scrolling|Scroll direction=Natural scrolling|Wheel=Natural scrolling|"
                "Touchpad|Pointing device|Restore defaults=Pointer",
    .icon = ICON_MOUSE,
    .group_end = true,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key,
    .tick = tick,
    .slide = slide,
};
